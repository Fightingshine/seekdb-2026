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
// Keep descriptor scratch bounded. Larger arrays and extended numeric or
// temporal types use the full comparator and its conversion/error rules.
struct FlatJsonValues
{
  static constexpr int64_t CAPACITY = 16;
  common::json::FlatScalar entries_[CAPACITY];
  int64_t count_ = -1;
  const uint8_t *bytes_ = nullptr;

  void decode(rust::Slice<const uint8_t> data, bool require_array)
  {
    bytes_ = data.data();
    count_ = common::json::flat_json_scalars(data, require_array,
        rust::Slice<common::json::FlatScalar>(entries_, CAPACITY));
  }

  bool contains(const FlatJsonValues &candidate) const
  {
    bool subset = true;
    for (int64_t i = 0; subset && i < candidate.count_; ++i) {
      const auto &needle = candidate.entries_[i];
      bool found = false;
      for (int64_t j = 0; !found && j < count_; ++j) {
        const auto &item = entries_[j];
        if (item.kind == needle.kind) {
          if (item.kind == common::json::FlatScalarKind::String) {
            found = item.length == needle.length
                && 0 == MEMCMP(bytes_ + item.value, candidate.bytes_ + needle.value, item.length);
          } else {
            found = item.value == needle.value;
          }
        }
      }
      subset = found;
    }
    return subset;
  }
};

struct ContainsCandidate
{
  std::optional<rust::Box<common::json::Query>> query_;
  FlatJsonValues flat_;
  bool is_null_ = false;
  bool ready_ = false;
};

class JsonContainsCtx : public ObExprOperatorCtx
{
public:
  ~JsonContainsCtx()
  {
    LOG_TRACE("JSON_CONTAINS execution counts", K(fast_rows_), K(fallback_rows_));
  }
  ContainsCandidate candidate_;
  // Keep one verified binary document for this expression's execution-constant
  // candidate. Row buffers and materialized LOBs can be reused by the next row.
  char last_target_[128];
  int32_t last_target_len_ = 0;
  bool last_match_ = false;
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

int eval_contains_row(const ObExpr &expr, ObEvalCtx &ctx, JsonContainsCtx &cache, ObDatum &res)
{
  int ret = OB_SUCCESS;
  bool is_null_result = false;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  std::optional<rust::Box<common::json::Query>> json_target;
  FlatJsonValues target;
  ObExpr &arg = *expr.args_[0];
  const bool static_candidate = expr.args_[1]->is_static_const_;
  ObString binary;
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
      if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, temp_allocator, *datum,
                    arg.datum_meta_, arg.obj_meta_.has_lob_header(), binary))) {
      } else if (static_candidate && cache.last_target_len_ > 0
                 && binary.length() == cache.last_target_len_
                 && 0 == MEMCMP(binary.ptr(), cache.last_target_, cache.last_target_len_)) {
        res.set_int(static_cast<int64_t>(cache.last_match_));
        ++cache.fast_rows_;
        return OB_SUCCESS;
      } else {
        target.decode(rust::Slice<const uint8_t>(
            reinterpret_cast<const uint8_t *>(binary.ptr()), binary.length()), true);
      }
    }
  }

  // An execution context owns the cached bytes. Dynamic parameters supplied
  // by a nested-loop rescan are deliberately excluded by is_static_const_.
  ContainsCandidate local;
  ContainsCandidate &candidate = static_candidate ? cache.candidate_ : local;
  if (OB_FAIL(ret)) {
  } else if (target.count_ < 0 && !is_null_result && OB_FAIL(get_native_json_query(
                 expr, ctx, temp_allocator, 0, json_target, is_null_result))) {
  } else if (!ObJsonExprHelper::is_convertible_to_json(expr.args_[1]->datum_meta_.type_)) {
    ret = OB_ERR_INVALID_TYPE_FOR_JSON;
    LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
  } else if (!is_null_result && !candidate.ready_) {
    if (OB_FAIL(get_native_json_query(expr, ctx, temp_allocator, 1, candidate.query_, candidate.is_null_))) {
    } else {
      if (expr.arg_cnt_ == 2 && !candidate.is_null_) {
        candidate.flat_.decode((*candidate.query_)->document_bytes(), false);
      }
      candidate.ready_ = true;
    }
  }
  is_null_result |= candidate.is_null_;

  common::json::BoolResult comparison = common::json::BoolResult();
  if (OB_SUCC(ret) && !is_null_result && target.count_ >= 0 && candidate.flat_.count_ >= 0) {
    comparison.value = target.contains(candidate.flat_);
    if (static_candidate && binary.length() > 0
        && binary.length() <= static_cast<int32_t>(sizeof(cache.last_target_))) {
      MEMCPY(cache.last_target_, binary.ptr(), binary.length());
      cache.last_target_len_ = binary.length();
      cache.last_match_ = comparison.value;
    }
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
    for (int64_t i = 0; OB_SUCC(ret) && i < size; ++i) {
      if (!skip.at(i) && !flags.at(i)) {
        guard.set_batch_idx(i);
        if (OB_FAIL(eval_contains_row(expr, ctx, *cache, results[i]))) {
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
