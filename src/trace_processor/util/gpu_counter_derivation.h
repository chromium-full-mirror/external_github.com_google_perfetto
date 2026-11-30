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

#ifndef SRC_TRACE_PROCESSOR_UTIL_GPU_COUNTER_DERIVATION_H_
#define SRC_TRACE_PROCESSOR_UTIL_GPU_COUNTER_DERIVATION_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/protozero/field.h"

namespace perfetto::trace_processor {

// Parsed and structurally validated GpuCounterSpec.Derivation.
struct GpuCounterDerivation {
  static constexpr size_t kMaxNodes = 64;
  static constexpr size_t kMaxDepth = 16;

  enum class Kind : uint8_t {
    kExpression,
    kOpaque,
    kOpaqueFactor,
  };

  enum class Operation : uint8_t {
    kAdd,
    kSubtract,
    kMultiply,
    kDivide,
    kMin,
    kMax,
  };

  enum class Builtin : uint8_t {
    kIntervalSeconds,
  };

  enum class NodeKind : uint8_t {
    kCounterId,
    kConstant,
    kBuiltin,
    kCall,
  };

  struct Node {
    NodeKind kind = NodeKind::kConstant;
    uint32_t counter_id = 0;
    double constant = 0.0;
    Builtin builtin = Builtin::kIntervalSeconds;
    Operation operation = Operation::kAdd;
    std::vector<uint32_t> argument_indices;
  };

  Kind kind = Kind::kOpaque;
  // Flat arena of Expression nodes in pre-order. Index 0 is the root when
  // `kind` is kExpression or kOpaqueFactor; empty when `kind` is kOpaque.
  std::vector<Node> nodes;
  // Deduplicated referenced counter IDs, sorted ascending.
  std::vector<uint32_t> source_counter_ids;
};

// Per-counter input entry for descriptor-scoped derivation validation.
struct GpuCounterDerivationSpec {
  uint32_t counter_id = 0;
  // True when the spec contained a derivation field on the wire, including
  // when structural parsing failed.
  bool has_derivation = false;
  // Present when `has_derivation` is true and structural parsing succeeded.
  std::optional<GpuCounterDerivation> derivation;
};

enum class GpuCounterDerivationStatus : uint8_t {
  kNone,
  kValid,
  kValidMissingSource,
  kInvalid,
};

// Decodes and structurally validates a serialized GpuCounterSpec.Derivation.
// Unknown field numbers on Derivation and Opaque are ignored for forward
// compatibility; unknown field numbers on Expression and Call are rejected.
// Negative zero constants are normalized to +0.0.
//
// Returns the parsed derivation on success, or std::nullopt if the wire bytes
// are malformed or violate any structural rule (missing or repeated oneof arm,
// wrong wire type, truncated bytes, unknown or unspecified enum value, invalid
// call arity, non-finite constant, duplicate Opaque source_counter_ids, or
// exceeding kMaxNodes or kMaxDepth).
[[nodiscard]] std::optional<GpuCounterDerivation> ParseGpuCounterDerivation(
    protozero::ConstBytes bytes);

// Validates cross-counter references across the unique counter specs of one
// GpuCounterDescriptor (self-references, flat leaf-kind rule, dependency
// cycles, and absent sources).
//
// Precondition: every entry in `specs` has a distinct `counter_id`.
// Returns one status per input entry in the same order; each entry's status is
// independent of the ordering of `specs`.
[[nodiscard]] std::vector<GpuCounterDerivationStatus>
ValidateGpuCounterDerivations(
    const std::vector<GpuCounterDerivationSpec>& specs);

// Formats a validated kExpression or kOpaqueFactor derivation as display-only
// parenthesized infix text. The output is not a stable parseable format.
//
// Precondition: `derivation.kind` is not kOpaque and `derivation.nodes` is
// non-empty.
// Returns the formatted expression string.
[[nodiscard]] std::string FormatGpuCounterDerivationExpression(
    const GpuCounterDerivation& derivation);

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_UTIL_GPU_COUNTER_DERIVATION_H_
