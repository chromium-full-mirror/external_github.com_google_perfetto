/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "src/trace_processor/util/gpu_counter_derivation.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/protozero/field.h"
#include "perfetto/protozero/scattered_heap_buffer.h"
#include "test/gtest_and_gmock.h"

#include "protos/perfetto/common/gpu_counter_descriptor.gen.h"
#include "protos/perfetto/common/gpu_counter_descriptor.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using DerivationProto =
    protos::pbzero::GpuCounterDescriptor::GpuCounterSpec::Derivation;
using ExpressionProto = DerivationProto::Expression;
using CallProto = ExpressionProto::Call;
using OpaqueProto = DerivationProto::Opaque;

void AppendVarint(uint64_t value, std::string* output) {
  while (value >= 0x80) {
    output->push_back(static_cast<char>((value & 0x7f) | 0x80));
    value >>= 7;
  }
  output->push_back(static_cast<char>(value));
}

std::string VarintField(uint32_t field_number, uint64_t value) {
  std::string output;
  AppendVarint((static_cast<uint64_t>(field_number) << 3) | 0, &output);
  AppendVarint(value, &output);
  return output;
}

std::string Fixed64Field(uint32_t field_number, double value) {
  std::string output;
  AppendVarint((static_cast<uint64_t>(field_number) << 3) | 1, &output);
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  for (int shift = 0; shift < 64; shift += 8) {
    output.push_back(static_cast<char>((bits >> shift) & 0xff));
  }
  return output;
}

std::string BytesField(uint32_t field_number, const std::string& payload) {
  std::string output;
  AppendVarint((static_cast<uint64_t>(field_number) << 3) | 2, &output);
  AppendVarint(payload.size(), &output);
  output.append(payload);
  return output;
}

protozero::ConstBytes AsConstBytes(const std::string& bytes) {
  return protozero::ConstBytes{reinterpret_cast<const uint8_t*>(bytes.data()),
                               bytes.size()};
}

std::string MakeCallDerivationBytes(DerivationProto::Operation operation,
                                    size_t argument_count) {
  protozero::HeapBuffered<DerivationProto> message;
  auto* call = message->set_expression()->set_call();
  call->set_operation(operation);
  for (size_t index = 0; index < argument_count; ++index) {
    call->add_arguments()->set_counter_id(static_cast<uint32_t>(index + 1));
  }
  return message.SerializeAsString();
}

// Builds a nested left-leaning ADD tree with exact Expression depth `depth`
// (and `2 * depth - 1` Expression nodes).
std::string MakeNestedExpressionBytes(size_t depth) {
  std::string expression =
      VarintField(ExpressionProto::kCounterIdFieldNumber, 1);
  for (size_t level = 2; level <= depth; ++level) {
    std::string call =
        VarintField(CallProto::kOperationFieldNumber,
                    DerivationProto::OPERATION_ADD) +
        BytesField(CallProto::kArgumentsFieldNumber, expression) +
        BytesField(CallProto::kArgumentsFieldNumber,
                   VarintField(ExpressionProto::kCounterIdFieldNumber, 2));
    expression = BytesField(ExpressionProto::kCallFieldNumber, call);
  }
  return BytesField(DerivationProto::kExpressionFieldNumber, expression);
}

TEST(GpuCounterDerivationTest, ParsesAndFormatsAllOperationsAndBuiltin) {
  // 100 * ($247 / ($246 + $247)) -> sorted deduped sources [246, 247].
  {
    protozero::HeapBuffered<DerivationProto> message;
    auto* multiply = message->set_expression()->set_call();
    multiply->set_operation(DerivationProto::OPERATION_MULTIPLY);
    multiply->add_arguments()->set_constant(100.0);
    auto* divide = multiply->add_arguments()->set_call();
    divide->set_operation(DerivationProto::OPERATION_DIVIDE);
    divide->add_arguments()->set_counter_id(247);
    auto* add = divide->add_arguments()->set_call();
    add->set_operation(DerivationProto::OPERATION_ADD);
    add->add_arguments()->set_counter_id(246);
    add->add_arguments()->set_counter_id(247);

    std::string bytes = message.SerializeAsString();
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->kind, GpuCounterDerivation::Kind::kExpression);
    EXPECT_EQ(parsed->nodes.size(), 7u);
    EXPECT_THAT(parsed->source_counter_ids, ElementsAre(246u, 247u));
    EXPECT_EQ(FormatGpuCounterDerivationExpression(*parsed),
              "100 * ($247 / ($246 + $247))");
  }

  // min(100, max(0, $12 - $15))
  {
    protozero::HeapBuffered<DerivationProto> message;
    auto* min_call = message->set_expression()->set_call();
    min_call->set_operation(DerivationProto::OPERATION_MIN);
    min_call->add_arguments()->set_constant(100.0);
    auto* max_call = min_call->add_arguments()->set_call();
    max_call->set_operation(DerivationProto::OPERATION_MAX);
    max_call->add_arguments()->set_constant(0.0);
    auto* subtract = max_call->add_arguments()->set_call();
    subtract->set_operation(DerivationProto::OPERATION_SUBTRACT);
    subtract->add_arguments()->set_counter_id(12);
    subtract->add_arguments()->set_counter_id(15);

    std::string bytes = message.SerializeAsString();
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(FormatGpuCounterDerivationExpression(*parsed),
              "min(100, max(0, $12 - $15))");
  }

  // ($195 * 64) / interval_seconds
  {
    protozero::HeapBuffered<DerivationProto> message;
    auto* divide = message->set_expression()->set_call();
    divide->set_operation(DerivationProto::OPERATION_DIVIDE);
    auto* multiply = divide->add_arguments()->set_call();
    multiply->set_operation(DerivationProto::OPERATION_MULTIPLY);
    multiply->add_arguments()->set_counter_id(195);
    multiply->add_arguments()->set_constant(64.0);
    divide->add_arguments()->set_builtin(
        DerivationProto::BUILTIN_INTERVAL_SECONDS);

    std::string bytes = message.SerializeAsString();
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_THAT(parsed->source_counter_ids, ElementsAre(195u));
    EXPECT_EQ(FormatGpuCounterDerivationExpression(*parsed),
              "($195 * 64) / interval_seconds");
  }

  // opaque_factor: 100 / $123
  {
    protozero::HeapBuffered<DerivationProto> message;
    auto* divide = message->set_opaque_factor()->set_call();
    divide->set_operation(DerivationProto::OPERATION_DIVIDE);
    divide->add_arguments()->set_constant(100.0);
    divide->add_arguments()->set_counter_id(123);

    std::string bytes = message.SerializeAsString();
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->kind, GpuCounterDerivation::Kind::kOpaqueFactor);
    EXPECT_THAT(parsed->source_counter_ids, ElementsAre(123u));
    EXPECT_EQ(FormatGpuCounterDerivationExpression(*parsed),
              "opaque * (100 / $123)");
  }
}

TEST(GpuCounterDerivationTest, ChecksOperationArityBoundaries) {
  for (auto operation : {DerivationProto::OPERATION_SUBTRACT,
                         DerivationProto::OPERATION_DIVIDE}) {
    EXPECT_FALSE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 0))));
    EXPECT_FALSE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 1))));
    EXPECT_TRUE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 2))));
    EXPECT_FALSE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 3))));
  }

  for (auto operation :
       {DerivationProto::OPERATION_ADD, DerivationProto::OPERATION_MULTIPLY,
        DerivationProto::OPERATION_MIN, DerivationProto::OPERATION_MAX}) {
    EXPECT_FALSE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 0))));
    EXPECT_FALSE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 1))));
    EXPECT_TRUE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 2))));
    EXPECT_TRUE(ParseGpuCounterDerivation(
        AsConstBytes(MakeCallDerivationBytes(operation, 3))));
  }
}

TEST(GpuCounterDerivationTest, ChecksDepthAndNodeLimits) {
  EXPECT_TRUE(ParseGpuCounterDerivation(AsConstBytes(
      MakeNestedExpressionBytes(GpuCounterDerivation::kMaxDepth))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      MakeNestedExpressionBytes(GpuCounterDerivation::kMaxDepth + 1))));

  // 1 root Call node + 63 leaf arguments = 64 nodes (allowed).
  EXPECT_TRUE(ParseGpuCounterDerivation(AsConstBytes(MakeCallDerivationBytes(
      DerivationProto::OPERATION_ADD, GpuCounterDerivation::kMaxNodes - 1))));
  // 1 root Call node + 64 leaf arguments = 65 nodes (rejected).
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(MakeCallDerivationBytes(
      DerivationProto::OPERATION_ADD, GpuCounterDerivation::kMaxNodes))));
}

TEST(GpuCounterDerivationTest, ValidatesConstantsAndNormalizesNegativeZero) {
  auto make_constant = [](double value) {
    return BytesField(
        DerivationProto::kExpressionFieldNumber,
        Fixed64Field(ExpressionProto::kConstantFieldNumber, value));
  };

  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(make_constant(std::numeric_limits<double>::quiet_NaN()))));
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(make_constant(std::numeric_limits<double>::infinity()))));
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(make_constant(-std::numeric_limits<double>::infinity()))));

  auto negative_zero =
      ParseGpuCounterDerivation(AsConstBytes(make_constant(-0.0)));
  ASSERT_TRUE(negative_zero.has_value());
  ASSERT_EQ(negative_zero->nodes.size(), 1u);
  EXPECT_FALSE(std::signbit(negative_zero->nodes[0].constant));
  EXPECT_EQ(FormatGpuCounterDerivationExpression(*negative_zero), "0");
}

TEST(GpuCounterDerivationTest, ParsesOpaqueEmptyUnpackedPackedAndRejectsDups) {
  // Empty opaque {}.
  {
    protozero::HeapBuffered<DerivationProto> message;
    message->set_opaque();
    std::string bytes = message.SerializeAsString();
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->kind, GpuCounterDerivation::Kind::kOpaque);
    EXPECT_THAT(parsed->nodes, IsEmpty());
    EXPECT_THAT(parsed->source_counter_ids, IsEmpty());
  }

  // Unpacked and packed mixed, sorted ascending.
  {
    std::string packed_payload;
    AppendVarint(30, &packed_payload);
    AppendVarint(10, &packed_payload);
    std::string opaque =
        VarintField(OpaqueProto::kSourceCounterIdsFieldNumber, 20) +
        BytesField(OpaqueProto::kSourceCounterIdsFieldNumber, packed_payload);
    std::string bytes = BytesField(DerivationProto::kOpaqueFieldNumber, opaque);
    auto parsed = ParseGpuCounterDerivation(AsConstBytes(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_THAT(parsed->source_counter_ids, ElementsAre(10u, 20u, 30u));
  }

  // Duplicate across unpacked and packed is rejected.
  {
    std::string packed_payload;
    AppendVarint(10, &packed_payload);
    std::string opaque =
        VarintField(OpaqueProto::kSourceCounterIdsFieldNumber, 10) +
        BytesField(OpaqueProto::kSourceCounterIdsFieldNumber, packed_payload);
    std::string bytes = BytesField(DerivationProto::kOpaqueFieldNumber, opaque);
    EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(bytes)));
  }

  // Truncated packed varint is rejected.
  {
    std::string truncated_packed(1, static_cast<char>(0x80));
    std::string opaque =
        BytesField(OpaqueProto::kSourceCounterIdsFieldNumber, truncated_packed);
    std::string bytes = BytesField(DerivationProto::kOpaqueFieldNumber, opaque);
    EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(bytes)));
  }
}

TEST(GpuCounterDerivationTest, RejectsMalformedWireAndHandlesUnknownFields) {
  const std::string leaf =
      VarintField(ExpressionProto::kCounterIdFieldNumber, 1);

  // Unset oneof kind on Derivation and Expression.
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes("")));
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(BytesField(DerivationProto::kExpressionFieldNumber, ""))));

  // Two distinct oneof arms and repeated same arm on Derivation.
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(BytesField(DerivationProto::kExpressionFieldNumber, leaf) +
                   BytesField(DerivationProto::kOpaqueFieldNumber, ""))));
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(BytesField(DerivationProto::kOpaqueFieldNumber, "") +
                   BytesField(DerivationProto::kOpaqueFieldNumber, ""))));

  // Two distinct oneof arms and repeated same arm on Expression.
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kExpressionFieldNumber,
      leaf + Fixed64Field(ExpressionProto::kConstantFieldNumber, 1.0)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber, leaf + leaf))));

  // Missing, repeated, unspecified, and unknown Call.operation.
  const std::string two_arguments =
      BytesField(CallProto::kArgumentsFieldNumber, leaf) +
      BytesField(CallProto::kArgumentsFieldNumber, leaf);
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kExpressionFieldNumber,
      BytesField(ExpressionProto::kCallFieldNumber, two_arguments)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kExpressionFieldNumber,
      BytesField(ExpressionProto::kCallFieldNumber,
                 VarintField(CallProto::kOperationFieldNumber, 1) +
                     VarintField(CallProto::kOperationFieldNumber, 1) +
                     two_arguments)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kExpressionFieldNumber,
      BytesField(
          ExpressionProto::kCallFieldNumber,
          VarintField(CallProto::kOperationFieldNumber, 0) + two_arguments)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 BytesField(ExpressionProto::kCallFieldNumber,
                            VarintField(CallProto::kOperationFieldNumber, 999) +
                                two_arguments)))));

  // Unspecified and unknown Builtin.
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 VarintField(ExpressionProto::kBuiltinFieldNumber, 0)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 VarintField(ExpressionProto::kBuiltinFieldNumber, 999)))));

  // Wrong wire types.
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(VarintField(DerivationProto::kOpaqueFieldNumber, 0))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 VarintField(ExpressionProto::kConstantFieldNumber, 1)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 Fixed64Field(ExpressionProto::kCounterIdFieldNumber, 1.0)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kOpaqueFieldNumber,
      Fixed64Field(OpaqueProto::kSourceCounterIdsFieldNumber, 1.0)))));

  // Truncated submessage.
  std::string valid = BytesField(DerivationProto::kExpressionFieldNumber, leaf);
  EXPECT_FALSE(ParseGpuCounterDerivation(
      AsConstBytes(valid.substr(0, valid.size() - 1))));

  // Unknown field 4 on Derivation is ignored for forward compatibility, while
  // an unknown oneof arm 5 alone is rejected.
  EXPECT_TRUE(
      ParseGpuCounterDerivation(AsConstBytes(valid + VarintField(4, 2))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(5, leaf))));

  // Unknown fields on Expression and Call are rejected.
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(BytesField(
      DerivationProto::kExpressionFieldNumber, leaf + VarintField(9, 1)))));
  EXPECT_FALSE(ParseGpuCounterDerivation(AsConstBytes(
      BytesField(DerivationProto::kExpressionFieldNumber,
                 BytesField(ExpressionProto::kCallFieldNumber,
                            VarintField(CallProto::kOperationFieldNumber, 1) +
                                two_arguments + VarintField(9, 1))))));
}

TEST(GpuCounterDerivationTest, ValidatesReferencesAndCyclesOrderIndependently) {
  auto make_opaque = [](uint32_t counter_id, std::vector<uint32_t> sources) {
    GpuCounterDerivation derivation;
    derivation.kind = GpuCounterDerivation::Kind::kOpaque;
    derivation.source_counter_ids = std::move(sources);
    return GpuCounterDerivationSpec{counter_id, true, std::move(derivation)};
  };
  auto make_expression = [](uint32_t counter_id,
                            std::vector<uint32_t> sources) {
    GpuCounterDerivation derivation;
    derivation.kind = GpuCounterDerivation::Kind::kExpression;
    derivation.source_counter_ids = std::move(sources);
    return GpuCounterDerivationSpec{counter_id, true, std::move(derivation)};
  };

  // 1: raw, 2: opaque <-> 3: opaque (cycle), 4: opaque -> 2 (points into cycle,
  // kept), 5: expression -> 6 (invalid spec, rejected), 6: invalid,
  // 7: expression -> 1, 99 (missing source, kept as kValidMissingSource).
  std::vector<GpuCounterDerivationSpec> specs = {
      GpuCounterDerivationSpec{1, false, std::nullopt},
      make_opaque(2, {3}),
      make_opaque(3, {2}),
      make_opaque(4, {2}),
      make_expression(5, {6}),
      GpuCounterDerivationSpec{6, true, std::nullopt},
      make_expression(7, {1, 99}),
  };
  auto statuses = ValidateGpuCounterDerivations(specs);
  EXPECT_THAT(statuses,
              ElementsAre(GpuCounterDerivationStatus::kNone,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kValid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kValidMissingSource));

  // Reversing the input order produces the exact same per-counter status.
  std::vector<GpuCounterDerivationSpec> reversed(specs.rbegin(), specs.rend());
  auto reversed_statuses = ValidateGpuCounterDerivations(reversed);
  EXPECT_THAT(reversed_statuses,
              ElementsAre(GpuCounterDerivationStatus::kValidMissingSource,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kValid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kInvalid,
                          GpuCounterDerivationStatus::kNone));
}

TEST(GpuCounterDerivationTest, CppGenDefaultConstructCopyMoveAndRoundTrip) {
  using GenSpec = protos::gen::GpuCounterDescriptor::GpuCounterSpec;
  using GenDerivation = GenSpec::Derivation;

  // Guards against CopyablePtr self-recursion stack overflow in cppgen_plugin.
  GenSpec default_spec;
  EXPECT_FALSE(default_spec.has_derivation());

  GenSpec spec;
  spec.set_counter_id(3);
  spec.set_name("ALU Utilization");
  auto* divide =
      spec.mutable_derivation()->mutable_opaque_factor()->mutable_call();
  divide->set_operation(GenDerivation::OPERATION_DIVIDE);
  divide->add_arguments()->set_constant(100.0);
  divide->add_arguments()->set_counter_id(123);

  GenSpec copied(spec);
  GenSpec moved(std::move(copied));
  std::string serialized = moved.SerializeAsString();

  GenSpec decoded;
  ASSERT_TRUE(decoded.ParseFromString(serialized));
  ASSERT_TRUE(decoded.has_derivation());
  ASSERT_TRUE(decoded.derivation().has_opaque_factor());
  EXPECT_EQ(decoded.derivation().opaque_factor().call().operation(),
            GenDerivation::OPERATION_DIVIDE);
  EXPECT_EQ(decoded.derivation().opaque_factor().call().arguments_size(), 2);

  GenSpec opaque_spec;
  opaque_spec.mutable_derivation()->mutable_opaque();
  GenSpec decoded_opaque;
  ASSERT_TRUE(decoded_opaque.ParseFromString(opaque_spec.SerializeAsString()));
  EXPECT_TRUE(decoded_opaque.derivation().has_opaque());
}

}  // namespace
}  // namespace perfetto::trace_processor
