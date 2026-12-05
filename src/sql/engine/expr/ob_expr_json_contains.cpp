/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SQL_ENG
#include "ob_expr_json_contains.h"
#include <optional>
#include "sql/engine/expr/ob_expr_json_func_helper.h"
#include "ob_expr_json_native_path.h"
#include "sql/engine/ob_exec_context.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase
{
namespace sql
{

ObExprJsonContains::ObExprJsonContains(ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, T_FUN_SYS_JSON_CONTAINS, N_JSON_CONTAINS, MORE_THAN_ONE, VALID_FOR_GENERATED_COL, NOT_ROW_DIMENSION)
{
}

ObExprJsonContains::~ObExprJsonContains()
{
}

int ObExprJsonContains::calc_result_typeN(ObExprResType &type,
                                          ObExprResType *types_stack,
                                          int64_t param_num,
                                          ObExprTypeCtx &type_ctx) const
{
  UNUSED(type_ctx);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3)) {
    ret = OB_ERR_PARAM_SIZE;
    ObString func_name_(N_JSON_CONTAINS);
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    type.set_int32();
    type.set_precision(DEFAULT_PRECISION_FOR_BOOL);
    type.set_scale(ObAccuracy::DDL_DEFAULT_ACCURACY[ObIntType].scale_);
    for (int64_t i = 0; OB_SUCC(ret) && i < 2; i++) {
      ObObjType in_type = types_stack[i].get_type();
      if (!ob_is_string_type(in_type)) {
      } else if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types_stack, i, N_JSON_CONTAINS))) {
      }
    }
    if (OB_SUCC(ret) && param_num == 3) {
      if (OB_FAIL(ObJsonExprHelper::is_valid_for_path(types_stack, 2))) {
      }
    }
  }
  return ret;
}

namespace
{
// Only the candidate is decoded up front. Its cached offsets refer to the
// bytes owned by query_ and never outlive that execution context.
struct ContainsCandidate
{
  static constexpr int64_t CAPACITY = 16;
  std::optional<rust::Box<common::json::Query>> query_;
  common::json::FlatScalar entries_[CAPACITY];
  rust::Slice<const uint8_t> bytes_;
  int64_t count_ = -1;
  bool is_null_ = false;
  bool ready_ = false;
};

// The common contiguous array representation has a fixed-width entry table.
// Unsupported values may compare equal through the full JSON comparator
// (for example a decimal and an integer), so they must request a fallback.
uint64_t read_packed_uint(const uint8_t *p, unsigned width)
{
  uint64_t value = p[0];
  for (unsigned i = 1; i < width; ++i) {
    value |= uint64_t(p[i]) << (8 * i);
  }
  return value;
}

bool read_array_varint(const uint8_t *data, uint64_t size, uint64_t &offset, uint64_t &value)
{
  value = 0;
  for (unsigned shift = 0; shift < 64 && offset < size; shift += 7) {
    const uint8_t byte = data[offset++];
    if (shift == 63 && byte > 1) { return false; }
    value |= uint64_t(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) { return true; }
  }
  return false;
}

int match_flat_entry(const uint8_t *array, uint64_t size, uint64_t payload_start,
                     const uint8_t *entry, unsigned width, const ContainsCandidate &candidate,
                     const common::json::FlatScalar &needle)
{
  using Kind = common::json::FlatScalarKind;
  uint64_t value = read_packed_uint(entry, width);
  const bool inlined = (entry[width] & 0x80) != 0;
  const auto type = static_cast<ObJsonNodeType>(entry[width] & 0x7f);
  if (!inlined && (value < payload_start || value >= size)) { return -1; }
  switch (type) {
    case ObJsonNodeType::J_STRING: {
      if (inlined || array[value++] != entry[width]) { return -1; }
      uint64_t length = 0;
      if (!read_array_varint(array, size, value, length) || length > size - value) { return -1; }
      // prepare_flat_candidate already validated the slice described by needle.
      return needle.kind == Kind::String && length == needle.length &&
             MEMCMP(array + value, candidate.bytes_.data() + needle.value, length) == 0;
    }
    case ObJsonNodeType::J_NULL:
      return needle.kind == Kind::Null;
    case ObJsonNodeType::J_BOOLEAN:
      return needle.kind == Kind::Boolean && ((inlined ? value : array[value]) != 0) == (needle.value != 0);
    case ObJsonNodeType::J_INT:
    case ObJsonNodeType::J_UINT: {
      if (!inlined) {
        uint64_t pos = value;
        if (!read_array_varint(array, size, pos, value)) { return -1; }
      } else if (type == ObJsonNodeType::J_INT && width < 8 && (entry[width - 1] & 0x80) != 0) {
        value |= UINT64_MAX << (width * 8);
      }
      const bool negative = type == ObJsonNodeType::J_INT && static_cast<int64_t>(value) < 0;
      return needle.kind == (negative ? Kind::Negative : Kind::Nonnegative) && needle.value == value;
    }
    default:
      return -1;
  }
}

int probe_array(const ObString &target, const ContainsCandidate &candidate)
{
  constexpr uint8_t DOC_HEADER = 30;
  auto *data = reinterpret_cast<const uint8_t *>(target.ptr());
  uint64_t size = target.length();
  if (size > 0 && data[0] == DOC_HEADER) {
    if (size < 8) { return -1; }
    const uint64_t extension = read_packed_uint(data, 8) >> 22;
    if (extension > size) { return -1; }
    if (extension != 0 && extension != size) {
      // A partially updated document can refer to a forwarded payload.
      return common::json::probe_flat_array(rust::Slice<const uint8_t>(data, size), candidate.bytes_,
          rust::Slice<const common::json::FlatScalar>(candidate.entries_, candidate.count_));
    }
    size -= 8;
    data += 8;
  }
  if (size < 2 || data[0] != static_cast<uint8_t>(ObJsonNodeType::J_ARRAY)) { return -1; }
  const unsigned width = 1U << (data[1] & 3);
  const unsigned count_width = 1U << ((data[1] >> 2) & 3);
  const unsigned size_width = 1U << ((data[1] >> 4) & 3);
  const unsigned header = 2 + count_width + size_width;
  if (size < header) { return -1; }
  const uint64_t count = read_packed_uint(data + 2, count_width);
  const uint64_t array_size = read_packed_uint(data + 2 + count_width, size_width);
  if (array_size > size || header > array_size || count > (array_size - header) / (width + 1)) { return -1; }
  const uint64_t payload_start = header + count * (width + 1);
  for (int64_t n = 0; n < candidate.count_; ++n) {
    bool found = false;
    for (uint64_t i = 0; !found && i < count; ++i) {
      int match = match_flat_entry(data, array_size, payload_start, data + header + i * (width + 1),
                                   width, candidate, candidate.entries_[n]);
      if (match < 0) { return -1; }
      found = match != 0;
    }
    if (!found) { return 0; }
  }
  return 1;
}

class JsonContainsCtx : public ObExprOperatorCtx
{
public:
  ~JsonContainsCtx()
  {
    LOG_TRACE("JSON_CONTAINS execution counts", K(fast_rows_), K(fallback_rows_));
  }
  ContainsCandidate candidate_;
  JsonPathCache paths_;
  int64_t fast_rows_ = 0;
  int64_t fallback_rows_ = 0;
};

int get_contains_ctx(const ObExpr &expr, ObEvalCtx &ctx, std::optional<JsonContainsCtx> &local,
                     JsonContainsCtx *&cache)
{
  int ret = OB_SUCCESS;
  if (!ctx.exec_ctx_.is_expr_op_ctx_inited() || expr.expr_ctx_id_ >= ctx.exec_ctx_.get_expr_op_size()) {
    cache = &local.emplace();
  } else if (OB_ISNULL(cache = static_cast<JsonContainsCtx *>(
                 ctx.exec_ctx_.get_expr_op_ctx(expr.expr_ctx_id_)))) {
    ret = ctx.exec_ctx_.create_expr_op_ctx(expr.expr_ctx_id_, cache);
  }
  return ret;
}

int eval_contains_row(const ObExpr &expr, ObEvalCtx &ctx, JsonContainsCtx &cache, ObDatum &res,
                      const ObDatum *batch_target = nullptr)
{
  int ret = OB_SUCCESS;
  // The cached candidate belongs to this execution. For ordinary inline JSON
  // borrow the target only for the duration of this probe.
  const ObExpr &target = *expr.args_[0];
  if (expr.arg_cnt_ == 2 && cache.candidate_.ready_ && cache.candidate_.count_ >= 0
      && !cache.candidate_.is_null_ && target.datum_meta_.type_ == ObJsonType) {
    ObDatum *evaluated = nullptr;
    if (nullptr == batch_target) {
      if (OB_FAIL(target.eval(ctx, evaluated))) {
        return ret;
      }
      batch_target = evaluated;
    }
    if (!batch_target->is_null()) {
      ObString bytes = batch_target->get_string();
      if (target.obj_meta_.has_lob_header()) {
        const auto *lob = reinterpret_cast<const ObLobCommon *>(bytes.ptr());
        if (bytes.length() >= sizeof(ObLobCommon) && lob->is_valid()
            && !lob->is_mem_loc_ && lob->in_row_ && !lob->is_init_) {
          bytes.assign_ptr(lob->buffer_, bytes.length() - sizeof(ObLobCommon));
        } else {
          bytes.reset();
        }
      }
      const int match = bytes.empty() ? -1 : probe_array(bytes, cache.candidate_);
      if (match >= 0) {
        res.set_int(match);
        ++cache.fast_rows_;
        return OB_SUCCESS;
      }
    }
  }
  bool is_null_result = false;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  std::optional<rust::Box<common::json::Query>> json_target;
  ObString target_binary;
  ObExpr &arg = *expr.args_[0];
  // Borrow in-row binary documents. Delta LOBs need the materialized view
  // produced by the generic JSON evaluator.
  if (expr.arg_cnt_ == 2 && arg.datum_meta_.type_ == ObJsonType) {
    ObDatum *datum = nullptr;
    bool partial = false;
    if (OB_FAIL(arg.eval(ctx, datum))) {
    } else if (datum->is_null()) {
      is_null_result = true;
    } else if (OB_FAIL(ObJsonExprHelper::is_allow_partial_update(expr, ctx, datum->get_string(), partial))) {
    } else if (!partial) {
      ret = ObJsonExprHelper::get_json_or_str_data(&arg, ctx, temp_allocator, target_binary, is_null_result);
    }
  }

  // An execution context owns the cached bytes. Dynamic parameters supplied
  // by a nested-loop rescan are deliberately excluded by is_static_const_.
  std::optional<ContainsCandidate> local;
  ContainsCandidate &candidate = expr.args_[1]->is_static_const_ ? cache.candidate_ : local.emplace();
  if (OB_FAIL(ret)) {
  } else if (target_binary.empty() && !is_null_result && OB_FAIL(get_native_json_query(
                 expr, ctx, temp_allocator, 0, json_target, is_null_result))) {
  } else if (!ObJsonExprHelper::is_convertible_to_json(expr.args_[1]->datum_meta_.type_)) {
    ret = OB_ERR_INVALID_TYPE_FOR_JSON;
    LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
  } else if (!is_null_result && !candidate.ready_) {
    if (OB_FAIL(get_native_json_query(expr, ctx, temp_allocator, 1, candidate.query_, candidate.is_null_))) {
    } else {
      if (expr.arg_cnt_ == 2 && !candidate.is_null_) {
        candidate.bytes_ = (*candidate.query_)->document_bytes();
        candidate.count_ = common::json::prepare_flat_candidate(candidate.bytes_,
            rust::Slice<common::json::FlatScalar>(candidate.entries_, ContainsCandidate::CAPACITY));
      }
      candidate.ready_ = true;
    }
  }
  is_null_result |= candidate.is_null_;

  common::json::BoolResult comparison = common::json::BoolResult();
  int8_t probe = -1;
  if (OB_SUCC(ret) && !is_null_result && !target_binary.empty() && candidate.count_ >= 0) {
    probe = probe_array(target_binary, candidate);
  }
  if (probe >= 0) {
    comparison.value = probe != 0;
    ++cache.fast_rows_;
  } else if (OB_SUCC(ret) && !is_null_result) {
    ++cache.fallback_rows_;
    if (!json_target.has_value() && OB_FAIL(get_native_json_query(expr, ctx, temp_allocator, 0,
                                                                 json_target, is_null_result))) {
    } else if (expr.arg_cnt_ == 2) {
      comparison = (*json_target)->contains(**candidate.query_);
    } else {
      ObDatum *path_data = NULL;
      if (OB_FAIL(temp_allocator.eval_arg(expr.args_[2], ctx, path_data))) {
      } else if (expr.args_[2]->datum_meta_.type_ == ObNullType || path_data->is_null()) {
        is_null_result = true;
      } else {
        ObString path_val = path_data->get_string();
        const common::json::Path *json_path = NULL;
        if (OB_FAIL(ObJsonExprHelper::get_json_or_str_data(
                expr.args_[2], ctx, temp_allocator, path_val, is_null_result))) {
        } else if (OB_FAIL(find_and_add_native_path_cache(
                       &cache.paths_, json_path, path_val, 2, false))) {
        } else {
          comparison = (*json_target)->contains_at_path(**candidate.query_, *json_path);
        }
      }
    }
  }

  if (OB_FAIL(ret)) {
  } else if (comparison.platform_error != OB_SUCCESS) {
    ret = comparison.platform_error;
  } else if (comparison.status != common::json::Status::Ok) {
    ret = comparison.status == common::json::Status::NumericOverflow
              ? OB_NUMERIC_OVERFLOW
              : comparison.status == common::json::Status::UnsupportedComparison
                    ? OB_OP_NOT_ALLOW : OB_ERR_INVALID_JSON_TEXT_IN_PARAM;
  } else if (comparison.is_null || is_null_result) {
    res.set_null();
  } else {
    res.set_int(static_cast<int64_t>(comparison.value));
  }
  return ret;
}

} // namespace

int ObExprJsonContains::eval_json_contains(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  int ret = OB_SUCCESS;
  std::optional<JsonContainsCtx> local;
  JsonContainsCtx *cache = nullptr;
  if (OB_FAIL(get_contains_ctx(expr, ctx, local, cache))) {
  } else {
    ret = eval_contains_row(expr, ctx, *cache, res);
  }
  return ret;
}

int ObExprJsonContains::eval_json_contains_batch(const ObExpr &expr, ObEvalCtx &ctx,
                                                 const ObBitVector &skip, int64_t size)
{
  int ret = OB_SUCCESS;
  std::optional<JsonContainsCtx> local;
  JsonContainsCtx *cache = nullptr;
  if (OB_FAIL(get_contains_ctx(expr, ctx, local, cache))) {
  } else if (OB_FAIL(expr.args_[0]->eval_batch(ctx, skip, size))) {
  } else {
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    ObBitVector &flags = expr.get_evaluated_flags(ctx);
    ObDatum *results = expr.locate_batch_datums(ctx);
    const ObDatum *targets = expr.args_[0]->locate_batch_datums(ctx);
    const int64_t stride = expr.args_[0]->is_batch_result() ? 1 : 0;
    for (int64_t i = 0; OB_SUCC(ret) && i < size; ++i) {
      if (!skip.at(i) && !flags.at(i)) {
        guard.set_batch_idx(i);
        if (OB_FAIL(eval_contains_row(expr, ctx, *cache, results[i], targets + i * stride))) {
        } else {
          flags.set(i);
        }
      }
    }
  }
  return ret;
}

int ObExprJsonContains::cg_expr(ObExprCGCtx &expr_cg_ctx,
                                const ObRawExpr &raw_expr,
                                ObExpr &rt_expr) const
{
  UNUSED(expr_cg_ctx);
  UNUSED(raw_expr);
  rt_expr.eval_func_ = eval_json_contains;
  rt_expr.eval_batch_func_ = eval_json_contains_batch;
  return OB_SUCCESS;
}

}
}
