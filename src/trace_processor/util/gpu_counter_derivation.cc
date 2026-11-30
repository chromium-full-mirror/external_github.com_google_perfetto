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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/protozero/field.h"
#include "perfetto/protozero/proto_decoder.h"
#include "perfetto/protozero/proto_utils.h"

#include "protos/perfetto/common/gpu_counter_descriptor.pbzero.h"

namespace perfetto::trace_processor {
namespace {

using DerivationProto =
    protos::pbzero::GpuCounterDescriptor::GpuCounterSpec::Derivation;
using ExpressionProto = DerivationProto::Expression;
using CallProto = ExpressionProto::Call;
using OpaqueProto = DerivationProto::Opaque;
using protozero::proto_utils::ProtoWireType;

std::optional<GpuCounterDerivation::Operation> ParseOperation(
    uint64_t raw_value) {
  switch (raw_value) {
    case DerivationProto::OPERATION_ADD:
      return GpuCounterDerivation::Operation::kAdd;
    case DerivationProto::OPERATION_SUBTRACT:
      return GpuCounterDerivation::Operation::kSubtract;
    case DerivationProto::OPERATION_MULTIPLY:
      return GpuCounterDerivation::Operation::kMultiply;
    case DerivationProto::OPERATION_DIVIDE:
      return GpuCounterDerivation::Operation::kDivide;
    case DerivationProto::OPERATION_MIN:
      return GpuCounterDerivation::Operation::kMin;
    case DerivationProto::OPERATION_MAX:
      return GpuCounterDerivation::Operation::kMax;
    default:
      return std::nullopt;
  }
}

std::optional<GpuCounterDerivation::Builtin> ParseBuiltin(uint64_t raw_value) {
  switch (raw_value) {
    case DerivationProto::BUILTIN_INTERVAL_SECONDS:
      return GpuCounterDerivation::Builtin::kIntervalSeconds;
    default:
      return std::nullopt;
  }
}

bool HasValidArity(GpuCounterDerivation::Operation operation,
                   size_t argument_count) {
  switch (operation) {
    case GpuCounterDerivation::Operation::kSubtract:
    case GpuCounterDerivation::Operation::kDivide:
      return argument_count == 2;
    case GpuCounterDerivation::Operation::kAdd:
    case GpuCounterDerivation::Operation::kMultiply:
    case GpuCounterDerivation::Operation::kMin:
    case GpuCounterDerivation::Operation::kMax:
      return argument_count >= 2;
  }
  PERFETTO_FATAL("Unhandled GpuCounterDerivation::Operation");
}

std::optional<uint32_t> ParseExpression(protozero::ConstBytes bytes,
                                        size_t depth,
                                        GpuCounterDerivation* derivation);

bool ParseCall(protozero::ConstBytes bytes,
               size_t depth,
               GpuCounterDerivation* derivation,
               GpuCounterDerivation::Node* node) {
  protozero::ProtoDecoder decoder(bytes);
  std::optional<GpuCounterDerivation::Operation> operation;

  for (protozero::Field field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    switch (field.id()) {
      case CallProto::kOperationFieldNumber: {
        if (operation.has_value() || field.type() != ProtoWireType::kVarInt) {
          return false;
        }
        operation = ParseOperation(field.as_uint64());
        if (!operation.has_value()) {
          return false;
        }
        break;
      }
      case CallProto::kArgumentsFieldNumber: {
        if (field.type() != ProtoWireType::kLengthDelimited) {
          return false;
        }
        std::optional<uint32_t> child_index =
            ParseExpression(field.as_bytes(), depth + 1, derivation);
        if (!child_index.has_value()) {
          return false;
        }
        node->argument_indices.push_back(*child_index);
        break;
      }
      default:
        // Reject unknown fields on Call so future semantic modifiers cannot be
        // silently ignored.
        return false;
    }
  }

  if (decoder.bytes_left() != 0 || !operation.has_value()) {
    return false;
  }
  if (!HasValidArity(*operation, node->argument_indices.size())) {
    return false;
  }

  node->kind = GpuCounterDerivation::NodeKind::kCall;
  node->operation = *operation;
  return true;
}

std::optional<uint32_t> ParseExpression(protozero::ConstBytes bytes,
                                        size_t depth,
                                        GpuCounterDerivation* derivation) {
  if (depth > GpuCounterDerivation::kMaxDepth ||
      derivation->nodes.size() >= GpuCounterDerivation::kMaxNodes) {
    return std::nullopt;
  }

  const auto node_index = static_cast<uint32_t>(derivation->nodes.size());
  derivation->nodes.emplace_back();

  GpuCounterDerivation::Node node;
  bool has_kind = false;
  protozero::ProtoDecoder decoder(bytes);

  for (protozero::Field field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    switch (field.id()) {
      case ExpressionProto::kCounterIdFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kVarInt) {
          return std::nullopt;
        }
        has_kind = true;
        node.kind = GpuCounterDerivation::NodeKind::kCounterId;
        node.counter_id = field.as_uint32();
        derivation->source_counter_ids.push_back(node.counter_id);
        break;
      }
      case ExpressionProto::kConstantFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kFixed64) {
          return std::nullopt;
        }
        double value = field.as_double();
        if (!std::isfinite(value)) {
          return std::nullopt;
        }
        if (value == 0.0) {
          value = 0.0;
        }
        has_kind = true;
        node.kind = GpuCounterDerivation::NodeKind::kConstant;
        node.constant = value;
        break;
      }
      case ExpressionProto::kBuiltinFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kVarInt) {
          return std::nullopt;
        }
        std::optional<GpuCounterDerivation::Builtin> builtin =
            ParseBuiltin(field.as_uint64());
        if (!builtin.has_value()) {
          return std::nullopt;
        }
        has_kind = true;
        node.kind = GpuCounterDerivation::NodeKind::kBuiltin;
        node.builtin = *builtin;
        break;
      }
      case ExpressionProto::kCallFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kLengthDelimited) {
          return std::nullopt;
        }
        has_kind = true;
        if (!ParseCall(field.as_bytes(), depth, derivation, &node)) {
          return std::nullopt;
        }
        break;
      }
      default:
        // Reject unknown fields on Expression so unrecognized oneof arms or
        // modifiers cannot be silently ignored.
        return std::nullopt;
    }
  }

  if (decoder.bytes_left() != 0 || !has_kind) {
    return std::nullopt;
  }

  derivation->nodes[node_index] = std::move(node);
  return node_index;
}

bool ParseOpaque(protozero::ConstBytes bytes,
                 std::vector<uint32_t>* source_counter_ids) {
  protozero::ProtoDecoder decoder(bytes);

  for (protozero::Field field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    if (field.id() != OpaqueProto::kSourceCounterIdsFieldNumber) {
      continue;
    }
    if (field.type() == ProtoWireType::kVarInt) {
      source_counter_ids->push_back(field.as_uint32());
    } else if (field.type() == ProtoWireType::kLengthDelimited) {
      protozero::ConstBytes packed = field.as_bytes();
      bool parse_error = false;
      for (protozero::PackedRepeatedFieldIterator<
               ProtoWireType::kVarInt, uint32_t> iterator(packed.data,
                                                          packed.size,
                                                          &parse_error);
           iterator; ++iterator) {
        source_counter_ids->push_back(*iterator);
      }
      if (parse_error) {
        return false;
      }
    } else {
      return false;
    }
  }

  if (decoder.bytes_left() != 0) {
    return false;
  }

  std::sort(source_counter_ids->begin(), source_counter_ids->end());
  return std::adjacent_find(source_counter_ids->begin(),
                            source_counter_ids->end()) ==
         source_counter_ids->end();
}

const char* InfixOperatorSymbol(GpuCounterDerivation::Operation operation) {
  switch (operation) {
    case GpuCounterDerivation::Operation::kAdd:
      return " + ";
    case GpuCounterDerivation::Operation::kSubtract:
      return " - ";
    case GpuCounterDerivation::Operation::kMultiply:
      return " * ";
    case GpuCounterDerivation::Operation::kDivide:
      return " / ";
    case GpuCounterDerivation::Operation::kMin:
    case GpuCounterDerivation::Operation::kMax:
      return nullptr;
  }
  PERFETTO_FATAL("Unhandled GpuCounterDerivation::Operation");
}

void AppendFormattedNode(const std::vector<GpuCounterDerivation::Node>& nodes,
                         uint32_t node_index,
                         bool parenthesize_infix,
                         std::string* output) {
  const GpuCounterDerivation::Node& node = nodes[node_index];
  switch (node.kind) {
    case GpuCounterDerivation::NodeKind::kCounterId: {
      base::StackString<16> formatted("$%u", node.counter_id);
      output->append(formatted.c_str(), formatted.len());
      return;
    }
    case GpuCounterDerivation::NodeKind::kConstant: {
      double value = node.constant == 0.0 ? 0.0 : node.constant;
      base::StackString<32> formatted("%.17g", value);
      output->append(formatted.c_str(), formatted.len());
      return;
    }
    case GpuCounterDerivation::NodeKind::kBuiltin:
      switch (node.builtin) {
        case GpuCounterDerivation::Builtin::kIntervalSeconds:
          output->append("interval_seconds");
          return;
      }
      PERFETTO_FATAL("Unhandled GpuCounterDerivation::Builtin");
    case GpuCounterDerivation::NodeKind::kCall: {
      const char* infix_symbol = InfixOperatorSymbol(node.operation);
      if (infix_symbol != nullptr) {
        if (parenthesize_infix) {
          output->push_back('(');
        }
        for (size_t position = 0; position < node.argument_indices.size();
             ++position) {
          if (position > 0) {
            output->append(infix_symbol);
          }
          AppendFormattedNode(nodes, node.argument_indices[position],
                              /*parenthesize_infix=*/true, output);
        }
        if (parenthesize_infix) {
          output->push_back(')');
        }
        return;
      }
      output->append(node.operation == GpuCounterDerivation::Operation::kMin
                         ? "min("
                         : "max(");
      for (size_t position = 0; position < node.argument_indices.size();
           ++position) {
        if (position > 0) {
          output->append(", ");
        }
        AppendFormattedNode(nodes, node.argument_indices[position],
                            /*parenthesize_infix=*/false, output);
      }
      output->push_back(')');
      return;
    }
  }
  PERFETTO_FATAL("Unhandled GpuCounterDerivation::NodeKind");
}

}  // namespace

std::optional<GpuCounterDerivation> ParseGpuCounterDerivation(
    protozero::ConstBytes bytes) {
  GpuCounterDerivation derivation;
  bool has_kind = false;
  protozero::ProtoDecoder decoder(bytes);

  for (protozero::Field field = decoder.ReadField(); field.valid();
       field = decoder.ReadField()) {
    switch (field.id()) {
      case DerivationProto::kExpressionFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kLengthDelimited) {
          return std::nullopt;
        }
        has_kind = true;
        derivation.kind = GpuCounterDerivation::Kind::kExpression;
        if (!ParseExpression(field.as_bytes(), /*depth=*/1, &derivation)
                 .has_value()) {
          return std::nullopt;
        }
        break;
      }
      case DerivationProto::kOpaqueFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kLengthDelimited) {
          return std::nullopt;
        }
        has_kind = true;
        derivation.kind = GpuCounterDerivation::Kind::kOpaque;
        if (!ParseOpaque(field.as_bytes(), &derivation.source_counter_ids)) {
          return std::nullopt;
        }
        break;
      }
      case DerivationProto::kOpaqueFactorFieldNumber: {
        if (has_kind || field.type() != ProtoWireType::kLengthDelimited) {
          return std::nullopt;
        }
        has_kind = true;
        derivation.kind = GpuCounterDerivation::Kind::kOpaqueFactor;
        if (!ParseExpression(field.as_bytes(), /*depth=*/1, &derivation)
                 .has_value()) {
          return std::nullopt;
        }
        break;
      }
      default:
        // Ignore unknown fields on Derivation for forward compatibility.
        break;
    }
  }

  if (decoder.bytes_left() != 0 || !has_kind) {
    return std::nullopt;
  }

  if (derivation.kind != GpuCounterDerivation::Kind::kOpaque) {
    std::sort(derivation.source_counter_ids.begin(),
              derivation.source_counter_ids.end());
    derivation.source_counter_ids.erase(
        std::unique(derivation.source_counter_ids.begin(),
                    derivation.source_counter_ids.end()),
        derivation.source_counter_ids.end());
  }
  return derivation;
}

std::vector<GpuCounterDerivationStatus> ValidateGpuCounterDerivations(
    const std::vector<GpuCounterDerivationSpec>& specs) {
  const size_t spec_count = specs.size();
  std::vector<GpuCounterDerivationStatus> statuses(
      spec_count, GpuCounterDerivationStatus::kNone);
  base::FlatHashMap<uint32_t, size_t> counter_id_to_index;
  for (size_t index = 0; index < spec_count; ++index) {
    bool inserted =
        counter_id_to_index.Insert(specs[index].counter_id, index).second;
    PERFETTO_DCHECK(inserted);
    if (specs[index].has_derivation) {
      statuses[index] = specs[index].derivation.has_value()
                            ? GpuCounterDerivationStatus::kValid
                            : GpuCounterDerivationStatus::kInvalid;
    }
  }

  std::vector<bool> has_missing_source(spec_count, false);
  std::vector<std::vector<size_t>> forward_edges(spec_count);
  std::vector<std::vector<size_t>> reverse_edges(spec_count);

  for (size_t index = 0; index < spec_count; ++index) {
    if (!specs[index].derivation.has_value()) {
      continue;
    }
    const GpuCounterDerivation& derivation = *specs[index].derivation;
    const bool requires_flat_leaf =
        derivation.kind == GpuCounterDerivation::Kind::kExpression ||
        derivation.kind == GpuCounterDerivation::Kind::kOpaqueFactor;

    for (uint32_t source_counter_id : derivation.source_counter_ids) {
      if (source_counter_id == specs[index].counter_id) {
        statuses[index] = GpuCounterDerivationStatus::kInvalid;
        continue;
      }
      const size_t* target_index = counter_id_to_index.Find(source_counter_id);
      if (target_index == nullptr) {
        has_missing_source[index] = true;
        continue;
      }
      const GpuCounterDerivationSpec& target = specs[*target_index];
      if (requires_flat_leaf) {
        const bool is_valid_leaf =
            !target.has_derivation ||
            (target.derivation.has_value() &&
             target.derivation->kind == GpuCounterDerivation::Kind::kOpaque);
        if (!is_valid_leaf) {
          statuses[index] = GpuCounterDerivationStatus::kInvalid;
        }
      }
      if (target.derivation.has_value()) {
        forward_edges[index].push_back(*target_index);
        reverse_edges[*target_index].push_back(index);
      }
    }
  }

  // Iterative Kosaraju's algorithm marks every spec belonging to a directed
  // cycle (SCC size > 1) as invalid without affecting specs that merely point
  // into a cycle. Self-loops are already rejected above.
  std::vector<uint8_t> visited(spec_count, 0);
  std::vector<size_t> finish_order;
  std::vector<std::pair<size_t, size_t>> traversal_stack;
  for (size_t start = 0; start < spec_count; ++start) {
    if (visited[start] || !specs[start].derivation.has_value()) {
      continue;
    }
    visited[start] = 1;
    traversal_stack.emplace_back(start, 0);
    while (!traversal_stack.empty()) {
      size_t node = traversal_stack.back().first;
      size_t& next_edge = traversal_stack.back().second;
      if (next_edge < forward_edges[node].size()) {
        size_t neighbor = forward_edges[node][next_edge++];
        if (!visited[neighbor]) {
          visited[neighbor] = 1;
          traversal_stack.emplace_back(neighbor, 0);
        }
      } else {
        finish_order.push_back(node);
        traversal_stack.pop_back();
      }
    }
  }

  std::fill(visited.begin(), visited.end(), 0);
  std::vector<size_t> component;
  std::vector<size_t> reverse_stack;
  for (auto iterator = finish_order.rbegin(); iterator != finish_order.rend();
       ++iterator) {
    if (visited[*iterator]) {
      continue;
    }
    component.clear();
    visited[*iterator] = 1;
    reverse_stack.push_back(*iterator);
    while (!reverse_stack.empty()) {
      size_t node = reverse_stack.back();
      reverse_stack.pop_back();
      component.push_back(node);
      for (size_t neighbor : reverse_edges[node]) {
        if (!visited[neighbor]) {
          visited[neighbor] = 1;
          reverse_stack.push_back(neighbor);
        }
      }
    }
    if (component.size() > 1) {
      for (size_t node : component) {
        statuses[node] = GpuCounterDerivationStatus::kInvalid;
      }
    }
  }

  for (size_t index = 0; index < spec_count; ++index) {
    if (statuses[index] == GpuCounterDerivationStatus::kValid &&
        has_missing_source[index]) {
      statuses[index] = GpuCounterDerivationStatus::kValidMissingSource;
    }
  }
  return statuses;
}

std::string FormatGpuCounterDerivationExpression(
    const GpuCounterDerivation& derivation) {
  PERFETTO_DCHECK(derivation.kind != GpuCounterDerivation::Kind::kOpaque);
  PERFETTO_DCHECK(!derivation.nodes.empty());

  std::string output;
  if (derivation.kind == GpuCounterDerivation::Kind::kOpaqueFactor) {
    output.append("opaque * ");
    AppendFormattedNode(derivation.nodes, /*node_index=*/0,
                        /*parenthesize_infix=*/true, &output);
    return output;
  }
  AppendFormattedNode(derivation.nodes, /*node_index=*/0,
                      /*parenthesize_infix=*/false, &output);
  return output;
}

}  // namespace perfetto::trace_processor
