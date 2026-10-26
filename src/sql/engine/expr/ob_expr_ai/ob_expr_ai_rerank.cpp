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
#include "ob_expr_ai_rerank.h"
#include <algorithm>
#include <cmath>
#include "query/ai/ob_ai_endpoint_resolver.h"
#include "share/rc/ob_server_runtime.h"
#include "lib/utility/utility.h"
#include "common/json_type/ob_json_common.h"
 
using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase 
{
namespace sql 
{

ObExprAIRerank::ObExprAIRerank(common::ObIAllocator &alloc)
: ObFuncExprOperator(alloc, 
                    T_FUN_SYS_AI_RERANK, 
                    N_AI_RERANK, 
                    MORE_THAN_ZERO,
                    NOT_VALID_FOR_GENERATED_COL, 
                    NOT_ROW_DIMENSION) 
{
}

ObExprAIRerank::~ObExprAIRerank() 
{
}

int ObExprAIRerank::calc_result_typeN(ObExprResType &type,
                                    ObExprResType *types_stack,
                                    int64_t param_num,
                                    common::ObExprTypeCtx &type_ctx) const {
  UNUSED(type_ctx);
  UNUSED(types_stack);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num < 3 || param_num > 4)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    if (!ob_is_string_type(types_stack[MODEL_IDX].get_type())) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_rerank, model key must be string type");
    } else if (!ob_is_string_type(types_stack[QUERY_IDX].get_type())) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_rerank, query must be string type");
    } else {
      types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      types_stack[QUERY_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    }
    ObObjType in_type = types_stack[DOCUMENTS_IDX].get_type();
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types_stack, DOCUMENTS_IDX, N_AI_RERANK))) {
    } else if (ob_is_string_type(in_type) && types_stack[DOCUMENTS_IDX].get_collation_type() != CS_TYPE_BINARY) {
      if (types_stack[DOCUMENTS_IDX].get_charset_type() != CHARSET_UTF8MB4) {
        types_stack[DOCUMENTS_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      }
    }
    if (OB_FAIL(ret)) {
    } else if (param_num == 4) {
      ObObjType doc_key_type = types_stack[DOC_KEY_IDX].get_type();
      if (doc_key_type == ObNullType) {
      } else if (ob_is_string_type(doc_key_type)) {
        types_stack[DOC_KEY_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      } else {  
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_rerank, doc key must be string type");
      }
    }

    if (OB_SUCC(ret)) {
      type.set_json();
      type.set_length((ObAccuracy::DDL_DEFAULT_ACCURACY[ObJsonType]).get_length());
    }
  }
  return ret;
}

int ObExprAIRerank::eval_ai_rerank(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  int ret = OB_SUCCESS;
  ObDatum *model_datum = nullptr;
  ObDatum *query_datum = nullptr;
  ObDatum *docs_datum = nullptr;
  ObDatum *key_datum = nullptr;
  if (expr.arg_cnt_ == 4
      ? OB_FAIL(expr.eval_param_value(ctx, model_datum, query_datum, docs_datum, key_datum))
      : OB_FAIL(expr.eval_param_value(ctx, model_datum, query_datum, docs_datum))) {
  } else if (model_datum->is_null() || query_datum->is_null() || docs_datum->is_null()) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    ObEvalCtx::TempAllocGuard guard(ctx);
    MultimodeAlloctor allocator(guard.get_allocator());
    ObString model_id;
    ObString query;
    ObString doc_key;
    const bool objects = key_datum != nullptr && !key_datum->is_null();
    ObIJsonBase *json = nullptr;
    ObJsonArray *documents = nullptr;
    ObJsonArray *texts = nullptr;
    ObJsonArray *output = nullptr;
    bool is_null = false;
    if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator,
            *model_datum, expr.args_[MODEL_IDX]->datum_meta_,
            expr.args_[MODEL_IDX]->obj_meta_.has_lob_header(), model_id))) {
    } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator,
            *query_datum, expr.args_[QUERY_IDX]->datum_meta_,
            expr.args_[QUERY_IDX]->obj_meta_.has_lob_header(), query))) {
    } else if (objects && OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator,
            *key_datum, expr.args_[DOC_KEY_IDX]->datum_meta_,
            expr.args_[DOC_KEY_IDX]->obj_meta_.has_lob_header(), doc_key))) {
    } else if (model_id.empty() || query.empty() || (objects && doc_key.empty())) {
      ret = OB_INVALID_ARGUMENT;
    } else if (OB_FAIL(ObJsonExprHelper::get_json_doc(expr, ctx, allocator, DOCUMENTS_IDX, json, is_null))) {
    } else if (is_null || OB_ISNULL(json) || json->json_type() != ObJsonNodeType::J_ARRAY
        || json->element_count() == 0) {
      ret = OB_INVALID_ARGUMENT;
    } else if (OB_FALSE_IT(documents = static_cast<ObJsonArray *>(json))) {
    } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, texts))) {
    } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, output))) {
    }
    // Validate all inputs before the first external request, retaining positional identity.
    for (uint64_t i = 0; OB_SUCC(ret) && i < documents->element_count(); ++i) {
      ObJsonNode *node = documents->get_value(i);
      if (OB_ISNULL(node) || (objects && node->json_type() != ObJsonNodeType::J_OBJECT)) {
        ret = OB_INVALID_ARGUMENT;
      } else {
        ObJsonNode *text = objects ? static_cast<ObJsonObject *>(node)->get_value(doc_key) : node;
        if (OB_ISNULL(text) || text->json_type() != ObJsonNodeType::J_STRING) {
          ret = OB_INVALID_ARGUMENT;
        } else if (OB_FAIL(texts->append(text))) {
        }
      }
    }
    struct RerankItem
    {
      int64_t index;
      double score;
      ObJsonObject *response;
    };
    ObArray<RerankItem> ranked;
    ObAIFuncExprInfo *info = nullptr;
    share::ObAiModelEndpointInfo endpoint;
    query::ObIAiEndpointResolver *resolver =
        ::oceanbase::share::server_service<::oceanbase::query::ObIAiEndpointResolver>();
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_id, info))) {
    } else if (OB_ISNULL(resolver)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(resolver->resolve_by_model_name(model_id, allocator, endpoint))) {
    } else {
      ObAIFuncModel model(allocator, *info, endpoint);
      const int64_t count = texts->element_count();
      const int64_t batch_limit = 20;
      for (int64_t start = 0; OB_SUCC(ret) && start < count; start += batch_limit) {
        const int64_t size = std::min(batch_limit, count - start);
        ObJsonArray *batch = nullptr;
        ObJsonArray *response = nullptr;
        ObSEArray<bool, 20> seen;
        if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, batch))) {
        }
        for (int64_t i = 0; OB_SUCC(ret) && i < size; ++i) {
          if (OB_FAIL(batch->append(texts->get_value(start + i)))) {
          } else if (OB_FAIL(seen.push_back(false))) {
          }
        }
        if (OB_FAIL(ret)) {
        } else if (OB_FAIL(model.call_rerank(query, batch, response))) {
        } else if (OB_ISNULL(response) || response->element_count() != size) {
          ret = OB_INVALID_DATA;
        }
        for (int64_t i = 0; OB_SUCC(ret) && i < size; ++i) {
          ObJsonNode *node = response->get_value(i);
          if (OB_ISNULL(node) || node->json_type() != ObJsonNodeType::J_OBJECT) {
            ret = OB_INVALID_DATA;
          } else {
            ObJsonObject *object = static_cast<ObJsonObject *>(node);
            ObJsonNode *index = object->get_value(INDEX_KEY);
            ObJsonNode *score = object->get_value(SCORE_KEY);
            int64_t local = -1;
            double numeric_score = 0;
            if (OB_ISNULL(index) || (index->json_type() != ObJsonNodeType::J_INT
                && index->json_type() != ObJsonNodeType::J_UINT)) {
              ret = OB_INVALID_DATA;
            } else if (index->json_type() == ObJsonNodeType::J_UINT && index->get_uint() >= size) {
              ret = OB_INVALID_DATA;
            } else if (OB_FALSE_IT(local = index->json_type() == ObJsonNodeType::J_INT
                    ? index->get_int() : static_cast<int64_t>(index->get_uint()))) {
            } else if (local < 0 || local >= size || seen.at(local)
                || OB_ISNULL(score) || !score->is_number()) {
              ret = OB_INVALID_DATA;
            } else if (OB_FAIL(score->to_double(numeric_score))) {
            } else if (!std::isfinite(numeric_score)) {
              ret = OB_INVALID_DATA;
            } else if (OB_FAIL(ranked.push_back(RerankItem{start + local, numeric_score, object}))) {
            } else {
              seen.at(local) = true;
            }
          }
        }
      }
    }
    if (OB_SUCC(ret)) {
      std::sort(ranked.begin(), ranked.end(), [](const RerankItem &a, const RerankItem &b) {
        return a.score != b.score ? a.score > b.score : a.index < b.index;
      });
      for (int64_t i = 0; OB_SUCC(ret) && i < ranked.count(); ++i) {
        const RerankItem &item = ranked.at(i);
        ObJsonObject *object = nullptr;
        ObJsonNode *original = objects ? documents->get_value(item.index) : item.response;
        if (OB_ISNULL(object = static_cast<ObJsonObject *>(original->clone(&allocator, true)))) {
          ret = OB_ALLOCATE_MEMORY_FAILED;
        } else if (objects) {
          ObJsonNode *score = item.response->get_value(SCORE_KEY);
          ret = object->add(MODEL_SCORE_KEY, score);
        } else {
          ObJsonInt *index = nullptr;
          if (OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, item.index, index))) {
          } else if (OB_FAIL(object->add(INDEX_KEY, index))) {
          }
        }
        if (OB_SUCC(ret)) {
          ret = output->append(object);
        }
      }
    }
    if (OB_SUCC(ret)) {
      ObString raw;
      if (OB_FAIL(output->get_raw_binary(raw, &allocator))) {
      } else if (OB_FAIL(ObJsonExprHelper::pack_json_str_res(expr, ctx, res, raw))) {
      }
    }
  }
  return ret;
}

int ObExprAIRerank::cg_expr(ObExprCGCtx &expr_cg_ctx, 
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
  //   bool got_data = false;
  //   ObObj const_data;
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
  //   } else {
  //     ObAIFuncExprInfo *info = OB_NEWx(ObAIFuncExprInfo, allocator, *allocator, T_FUN_SYS_AI_RERANK);
  //     if (OB_ISNULL(info)) {
  //       ret = OB_ALLOCATE_MEMORY_FAILED;
  //       LOG_WARN("failed to allocate memory for ai rerank info", K(ret));
  //     } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(*allocator, const_data.get_string(), *expr_cg_ctx.schema_guard_, info))) {
  //       LOG_WARN("failed to get ai func info", K(ret), K(const_data.get_string()));
  //     } else {
  //       rt_expr.extra_info_ = info;
  //     }
  //   }
  // }
  if (OB_SUCC(ret)) {
    rt_expr.eval_func_ = ObExprAIRerank::eval_ai_rerank;
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
