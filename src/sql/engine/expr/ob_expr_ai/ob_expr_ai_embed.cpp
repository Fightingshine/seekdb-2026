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
#include "ob_expr_ai_embed.h"
#include "common/json_type/json_builder.h"
#include "query/ai/ob_ai_endpoint_resolver.h"
#include "share/rc/ob_server_runtime.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase 
{
namespace sql 
{
ObExprAIEmbed::ObExprAIEmbed(common::ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, 
                        T_FUN_SYS_AI_EMBED, 
                        N_AI_EMBED, 
                        MORE_THAN_ZERO,
                        NOT_VALID_FOR_GENERATED_COL, 
                        NOT_ROW_DIMENSION) 
{
}

ObExprAIEmbed::~ObExprAIEmbed() 
{
}

int ObExprAIEmbed::calc_result_typeN(ObExprResType &type,
                                     ObExprResType *types_stack,
                                     int64_t param_num,
                                     common::ObExprTypeCtx &type_ctx) const 
{
  UNUSED(type_ctx);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3 || param_num < 2)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    types_stack[MODEL_IDX].set_calc_type(ObVarcharType);
    types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    const ObObjType content_type = types_stack[CONTENT_IDX].get_type();
    if (ob_is_string_type(content_type)) {
      types_stack[CONTENT_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    } else if (content_type != ObNullType && content_type != ObJsonType) {
      ret = OB_ERR_INVALID_TYPE_FOR_OP;
    }
    if (OB_SUCC(ret) && param_num == 3) {
      if (ob_is_integer_type(types_stack[DIM_IDX].get_type())) {
        types_stack[DIM_IDX].set_calc_type(ObIntType);
        types_stack[DIM_IDX].set_precision(10);
        types_stack[DIM_IDX].set_scale(0);
      } else {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be an integer, not a decimal or float");
      }
    }
    type.set_varchar();
    type.set_collation_type(CS_TYPE_UTF8MB4_BIN);
    type.set_collation_level(CS_LEVEL_COERCIBLE);
  }
  return ret;
}

namespace {
int append_embedding_input(const ObExpr &arg, ObEvalCtx &ctx, ObIAllocator &allocator,
                           const ObDatum &datum, JsonContainerBuilder &inputs, bool &missing)
{
  int ret = OB_SUCCESS;
  ObString content;
  missing = false;
  if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, datum,
          arg.datum_meta_, arg.obj_meta_.has_lob_header(), content))) {
  } else if (arg.datum_meta_.type_ != ObJsonType) {
    missing = content.empty();
    if (!missing) {
      ret = inputs.append_string(ObString(), content);
    }
  } else {
    ObIJsonBase *input = nullptr;
    ObIJsonBase *type = nullptr;
    ObIJsonBase *value = nullptr;
    if (OB_FAIL(ObJsonBaseFactory::get_json_base(&allocator, content, ObJsonInType::JSON_BIN, input))) {
    } else if (input->json_type() == ObJsonNodeType::J_NULL) {
      missing = true;
    } else if (input->json_type() == ObJsonNodeType::J_STRING) {
      missing = input->get_data_length() == 0;
    } else if (input->json_type() != ObJsonNodeType::J_OBJECT) {
      ret = OB_INVALID_ARGUMENT;
    } else if (OB_FAIL(input->get_object_value("type", type))) {
      if (ret == OB_SEARCH_NOT_FOUND) {
        ret = OB_INVALID_ARGUMENT;
      }
    } else if (type->json_type() != ObJsonNodeType::J_STRING) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      const ObString kind = ObAIFuncJsonUtils::string_value(type);
      if (kind != "text" && kind != "image_uri") {
        ret = OB_INVALID_ARGUMENT;
      } else if (OB_FAIL(input->get_object_value(kind, value))) {
        if (ret == OB_SEARCH_NOT_FOUND) {
          ret = OB_SUCCESS;
          missing = true;
        }
      } else if (value->json_type() == ObJsonNodeType::J_NULL) {
        missing = true;
      } else if (value->json_type() != ObJsonNodeType::J_STRING) {
        ret = OB_INVALID_ARGUMENT;
      } else {
        missing = value->get_data_length() == 0;
      }
    }
    if (OB_SUCC(ret) && !missing) {
      // Keep the typed object, including image_revision, in the provider payload.
      ret = inputs.append(ObString(), content);
    }
  }
  return ret;
}

int embed_inputs(ObIAllocator &allocator, const ObString &model_id, int64_t dimension,
                 JsonContainerBuilder &builder, ObArray<ObString> &results)
{
  int ret = OB_SUCCESS;
  ObAIFuncExprInfo *info = nullptr;
  share::ObAiModelEndpointInfo endpoint;
  ObIJsonBase *inputs = nullptr;
  ObIJsonBase *config = nullptr;
  ObIJsonBase *dimension_node = nullptr;
  auto *resolver = share::server_service<query::ObIAiEndpointResolver>();
  if (OB_FAIL(ObAIFuncJsonUtils::finish_array(allocator, builder, inputs))) {
  } else if (dimension > 0 && OB_FAIL(ObAIFuncJsonUtils::get_json_object(allocator, config))) {
  } else if (dimension > 0 && OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, dimension, dimension_node))) {
  } else if (dimension > 0 && OB_FAIL(ObAIFuncJsonUtils::object_set(allocator, config, "dimensions", dimension_node))) {
  } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_id, info))) {
  } else if (OB_ISNULL(resolver)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(resolver->resolve_by_model_name(model_id, allocator, endpoint))) {
  } else {
    ObAIFuncModel model(allocator, *info, endpoint);
    ret = model.call_dense_embedding_vector_v2(*inputs, config, results);
  }
  return ret;
}
} // namespace

int ObExprAIEmbed::eval_ai_embed(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res) 
{
  INIT_SUCC(ret);
  ObDatum *arg_model_id = nullptr;
  ObDatum *arg_content = nullptr;
  ObDatum *arg_dim = nullptr;
  if (expr.arg_cnt_ == 3 ? OB_FAIL(expr.eval_param_value(ctx, arg_model_id, arg_content, arg_dim))
                         : OB_FAIL(expr.eval_param_value(ctx, arg_model_id, arg_content))) {
  } else if (arg_model_id->is_null() || arg_content->is_null()
             || (OB_NOT_NULL(arg_dim) && arg_dim->is_null())) {
    res.set_null();
  } else {
    ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
    MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
    lib::ObMallocHookAttrGuard malloc_guard(lib::ObMemAttr(N_AI_EMBED));
    const ObString model_id = arg_model_id->get_string();
    const int64_t dimension = arg_dim != nullptr ? arg_dim->get_int() : 0;
    JsonContainerBuilder inputs(false);
    ObArray<ObString> results;
    bool missing = false;
    if (OB_FAIL(append_embedding_input(*expr.args_[CONTENT_IDX], ctx, temp_allocator,
                                       *arg_content, inputs, missing))) {
    } else if (missing) {
      res.set_null();
    } else if (model_id.empty()) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, model id is empty");
    } else if (arg_dim != nullptr && dimension <= 0) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be a positive integer");
    } else if (OB_FAIL(embed_inputs(temp_allocator, model_id, dimension, inputs, results))) {
    } else if (results.count() != 1) {
      ret = OB_INVALID_DATA;
    } else {
      ret = ObAIFuncUtils::set_string_result(expr, ctx, res, results.at(0));
    }
  }
  return ret;
}

int ObExprAIEmbed::eval_ai_embed_batch(const ObExpr &expr,
                                       ObEvalCtx &ctx,
                                       const ObBitVector &skip,
                                       int64_t batch_size)
{
  INIT_SUCC(ret);
  ObDatumVector result_datums = expr.locate_expr_datumvector(ctx);
  ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  lib::ObMallocHookAttrGuard malloc_guard(lib::ObMemAttr(N_AI_EMBED));

  for (int64_t i = 0; OB_SUCC(ret) && i < expr.arg_cnt_; ++i) {
    if (OB_FAIL(expr.args_[i]->eval_batch(ctx, skip, batch_size))) {
    }
  }
  ObDatumVector model_datums;
  ObDatumVector content_datums;
  ObDatumVector dim_datums;
  if (OB_SUCC(ret)) {
    model_datums = expr.args_[MODEL_IDX]->locate_expr_datumvector(ctx);
    content_datums = expr.args_[CONTENT_IDX]->locate_expr_datumvector(ctx);
    if (expr.arg_cnt_ == 3) {
      dim_datums = expr.args_[DIM_IDX]->locate_expr_datumvector(ctx);
    }
  }

  for (int64_t seed = 0; OB_SUCC(ret) && seed < batch_size; ++seed) {
    if (skip.at(seed) || eval_flags.at(seed)) {
      continue;
    }
    ObDatum *model_datum = model_datums.at(seed);
    ObDatum *content_datum = content_datums.at(seed);
    ObDatum *dim_datum = expr.arg_cnt_ == 3 ? dim_datums.at(seed) : nullptr;
    if (model_datum->is_null() || content_datum->is_null()
        || (OB_NOT_NULL(dim_datum) && dim_datum->is_null())) {
      eval_flags.set(seed);
      result_datums.at(seed)->set_null();
      continue;
    }

    const ObString model_id = model_datum->get_string();
    const int64_t dimension = OB_NOT_NULL(dim_datum) ? dim_datum->get_int() : 0;
    ObArray<int64_t> row_indices;
    JsonContainerBuilder inputs(false);
    for (int64_t row = seed; OB_SUCC(ret) && row < batch_size; ++row) {
      if (skip.at(row) || eval_flags.at(row)
          || model_datums.at(row)->is_null() || content_datums.at(row)->is_null()
          || (expr.arg_cnt_ == 3 && dim_datums.at(row)->is_null())) {
        continue;
      }
      const int64_t row_dimension = expr.arg_cnt_ == 3 ? dim_datums.at(row)->get_int() : 0;
      if (model_datums.at(row)->get_string() == model_id && row_dimension == dimension) {
        bool missing = false;
        if (OB_FAIL(append_embedding_input(*expr.args_[CONTENT_IDX], ctx, temp_allocator,
                                           *content_datums.at(row), inputs, missing))) {
        } else if (missing) {
          result_datums.at(row)->set_null();
          eval_flags.set(row);
        } else {
          ret = row_indices.push_back(row);
        }
      }
    }

    if (OB_SUCC(ret) && !row_indices.empty()) {
      ObArray<ObString> results;
      if (model_id.empty()) {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, model id is empty");
      } else if (dim_datum != nullptr && dimension <= 0) {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be a positive integer");
      } else if (OB_FAIL(embed_inputs(temp_allocator, model_id, dimension, inputs, results))) {
      } else if (results.count() != row_indices.count()) {
        ret = OB_INVALID_DATA;
      } else {
        for (int64_t i = 0; OB_SUCC(ret) && i < results.count(); ++i) {
          const int64_t row = row_indices.at(i);
          const ObString &result = results.at(i);
          char *result_buf = expr.get_str_res_mem(ctx, result.length(), row);
          if (OB_ISNULL(result_buf)) {
            ret = OB_ALLOCATE_MEMORY_FAILED;
          } else {
            MEMCPY(result_buf, result.ptr(), result.length());
            result_datums.at(row)->set_string(result_buf, result.length());
            eval_flags.set(row);
          }
        }
      }
    }
  }
  return ret;
}

int ObExprAIEmbed::cg_expr(ObExprCGCtx &expr_cg_ctx, 
                           const ObRawExpr &raw_expr,
                           ObExpr &rt_expr) const 
{
  int ret = OB_SUCCESS;
  // TODO: support schema version match in plan cache for ai func
  // const ObRawExpr *model_key = raw_expr.get_param_expr(0);
  // if (OB_NOT_NULL(model_key)
  //     && (model_key->is_static_scalar_const_expr() || model_key->is_const_expr())
  //     && model_key->get_expr_type() != T_OP_GET_USER_VAR &&
  //     OB_NOT_NULL(expr_cg_ctx.schema_guard_)) {
  //   ObIAllocator *allocator = expr_cg_ctx.allocator_;
  //   ObExecContext *exec_ctx = expr_cg_ctx.session_->get_cur_exec_ctx();
  //   ObObj const_data;
  //   bool got_data = false;
  //   ObAIFuncExprInfo *info = nullptr;
  //   if (OB_ISNULL(allocator)) {
  //     ret = OB_ERR_UNEXPECTED;
  //     LOG_WARN("allocator is null", K(ret));
  //   } else if (OB_FAIL(ObSQLUtils::calc_const_or_calculable_expr(exec_ctx,
  //                                                         model_key,
  //                                                         const_data,
  //                                                         got_data,
  //                                                         *allocator))) {
  //     LOG_WARN("failed to calc offset expr", K(ret));
  //   } else if (!got_data || const_data.is_null()) {
  //   } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(*allocator, const_data.get_string(), *expr_cg_ctx.schema_guard_, info))) {
  //     LOG_WARN("failed to get ai func info", K(ret), K(const_data.get_string()));
  //   } else {
  //     rt_expr.extra_info_ = info;
  //   }
  // }

  if (OB_SUCC(ret)) {
    rt_expr.eval_func_ = ObExprAIEmbed::eval_ai_embed;
    rt_expr.eval_batch_func_ = ObExprAIEmbed::eval_ai_embed_batch;
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
