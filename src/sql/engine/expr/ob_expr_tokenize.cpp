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

#include "sql/engine/expr/ob_expr_tokenize.h"

#include "lib/alloc/alloc_struct.h"
#include "lib/allocator/page_arena.h"
#include "lib/charset/ob_charset.h"
#include "common/json_type/ob_json_base.h"
#include "common/json_type/ob_json_tree.h"
#include "common/json_type/ob_json_bin.h"
#include "lib/ob_errno.h"
#include "lib/oblog/ob_log_module.h"
#include "lib/string/ob_string.h"
#include "lib/utility/ob_macro_utils.h"
#include "object/ob_object.h"
#include "sql/resolver/ddl/ob_fts_index_builder_util.h"
#include "share/ob_json_access_utils.h"
#include "data_plane/fts/ob_fts_parser_helper.h"
#include "data_plane/fts/dict/ob_gen_dic_loader.h"
#include "data_plane/fts/ob_fts_parser_property.h"
#include "storage/fts/dict/ob_ft_dict_hub.h"
#include "sql/session/ob_sql_session_info.h"

#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/expr/ob_expr_json_func_helper.h" // file not self-contained, there're logs inside.

namespace oceanbase
{
namespace sql
{
ObExprTokenize::ObExprTokenize(common::ObIAllocator &alloc)
    : ObStringExprOperator(alloc,
                           T_FUN_TOKENIZE,
                           N_TOKENIZE,
                           MORE_THAN_ZERO,
                           VALID_FOR_GENERATED_COL)
{
}

ObExprTokenize::~ObExprTokenize() {}

int ObExprTokenize::eval_tokenize(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &expr_datum)
{
  int ret = OB_SUCCESS;

  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  common::ObArenaAllocator &temp_allocator = tmp_alloc_g.get_allocator();

  ObIJsonBase *json_result = nullptr;
  TokenizeParam param;
  storage::TokenizeSessionState *state = nullptr;
  if (nullptr != ctx.exec_ctx_.get_my_session()) {
    state = ctx.exec_ctx_.get_my_session()->get_tokenize_state();
    if (nullptr != state && !state->try_acquire()) { state = nullptr; }
  }
  struct Lease {
    storage::TokenizeSessionState *state_;
    ~Lease() { if (nullptr != state_) { state_->release(); } }
  } lease{state};

  // check param num, which is checked in ObExprOperator::calc_result_typeN.
  if (OB_UNLIKELY(expr.arg_cnt_ < 1 || expr.arg_cnt_ > 3)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(parse_param(expr, ctx, temp_allocator, param, state))) {
  } else {
    // TOKENIZE is a pure function of the validated arguments and the dictionary content.
    // A session memo can therefore replay the exact bytes the miss path produced. The key
    // spans every argument plus the process-wide dictionary epoch; anything unusual
    // (non-string options, oversized input, failed lease) simply skips the memo.
    const bool memo_ok = nullptr != state && param.key_.cacheable_
        && !param.fulltext_.empty()
        && param.fulltext_.length() <= storage::TokenizeResultCache::MAX_TEXT_BYTES;
    ObString memo_value;
    if (memo_ok && state->results().find(param.key_, param.output_mode_, param.fulltext_,
                                         storage::ObFTDictHub::global_dictionary_epoch(),
                                         memo_value)) {
      ret = ObJsonExprHelper::pack_json_str_res(expr, ctx, expr_datum, memo_value);
    } else if (OB_FAIL(tokenize_fulltext(param, param.output_mode_, temp_allocator, json_result, state))) {
    } else if (nullptr == json_result) {
      ret = ObJsonExprHelper::pack_json_res(expr, ctx, temp_allocator, json_result, expr_datum);
    } else {
      // Mirror exactly the non-diff branch of pack_json_res, and keep the bytes it produces.
      // Anything that needs JSON-diff packing falls back to the original call with no memo.
      bool pack_diff = false;
      if (json_result->is_bin()
          && OB_FAIL(static_cast<ObJsonBin *>(json_result)->should_pack_diff(pack_diff))) {
      } else if (pack_diff) {
        ret = ObJsonExprHelper::pack_json_res(expr, ctx, temp_allocator, json_result, expr_datum);
      } else {
        ObString raw;
        if (OB_FAIL(share::ObJsonWrapper::get_raw_binary(json_result, raw, &temp_allocator))) {
        } else if (OB_FAIL(ObJsonExprHelper::pack_json_str_res(expr, ctx, expr_datum, raw))) {
        } else if (memo_ok) {
          // A full or unusable memo only skips retention; it never fails the statement.
          state->results().remember(param.key_, param.output_mode_, param.fulltext_,
                                    storage::ObFTDictHub::global_dictionary_epoch(), raw);
        }
      }
    }
  }

  return ret;
}

int ObExprTokenize::tokenize_fulltext(const TokenizeParam &param,
                                      TokenizeParam::OUTPUT_MODE mode,
                                      ObIAllocator &allocator,
                                      ObIJsonBase *&result, storage::TokenizeSessionState *state)
{
  int ret = OB_SUCCESS;
  storage::ObFTParseHelper local_helper;
  const int64_t ft_word_bkt_cnt = MIN(MAX(param.fulltext_.length() / 2, 2), 997);
  int64_t doc_len = 0;
  storage::ObFTWordMap local_map;
  storage::ObFTParseHelper *helper = &local_helper;
  storage::ObFTWordMap *words = &local_map;

  if (TokenizeParam::OUTPUT_MODE::DEFAULT != mode && TokenizeParam::OUTPUT_MODE::ALL != mode) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    if (nullptr != state && param.fulltext_.length() <= storage::TokenizeSessionState::MAX_DOCUMENT_BYTES) {
      ret = state->prepare(param.config_, allocator, param.fulltext_.length());
      if (OB_SUCC(ret)) { helper = &state->helper(); words = &state->words(); }
      else if (OB_ALLOCATE_MEMORY_FAILED == ret) { state->discard_workspace(); ret = OB_SUCCESS; }
    }
    if (OB_SUCC(ret) && helper == &local_helper) {
      if (OB_FAIL(local_helper.init(&allocator, param.config_.parser_, param.config_.property_))) {
      } else if (OB_FAIL(local_map.create(ft_word_bkt_cnt, common::ObMemAttr("FTWordMap")))) {
      }
    }
    if (OB_SUCC(ret) && !param.fulltext_.empty()) {
      ret = helper->segment(param.meta_, param.fulltext_.ptr(), param.fulltext_.length(), doc_len, *words);
    }
    if (OB_SUCC(ret)) {
      ret = TokenizeParam::DEFAULT == mode ? helper->make_token_array_json(*words, result)
                                          : helper->make_detail_json(*words, doc_len, result);
    }
  }
  return ret;
}

ObExprTokenize::TokenizeParam ::TokenizeParam()
  : allocator_(ObMemAttr("TokenizeParam")),
    parser_name_(ObString(OB_DEFAULT_FULLTEXT_PARSER_NAME)),
    meta_(),
    fulltext_(),
    output_mode_(OUTPUT_MODE::DEFAULT)
{
}

int ObExprTokenize::TokenizeParam::parse_json_param(const ObIJsonBase *obj)
{
  int ret = OB_SUCCESS;
  ObString str;
  ObIJsonBase *val;

  if (OB_UNLIKELY(nullptr == obj)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (ObJsonNodeType::J_OBJECT != obj->json_type()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (obj->element_count() == 0) {
    // no data
  } else if (OB_FAIL(obj->get_object_value(0, str, val))) {
  } else if (0 == str.case_compare(CASE_INDICATOR_STR)) {
    if (ObJsonNodeType::J_STRING != val->json_type()) {
      ret = OB_INVALID_ARGUMENT;
    } else if (0 == ObString(val->get_data_length(), val->get_data()).case_compare("UPPER")) {
    } else if (0 == ObString(val->get_data_length(), val->get_data()).case_compare("LOWER")) {
    } else {
      ret = OB_INVALID_ARGUMENT;
    }
    ret = OB_NOT_SUPPORTED;
    LOG_USER_ERROR(OB_NOT_SUPPORTED, "case indentifier");
  } else if (0 == str.case_compare(OUTPUT_MODE_STR)) {
    if (ObJsonNodeType::J_STRING != val->json_type()) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "output mode should be string default or all");
    } else if (0 == ObString(val->get_data_length(), val->get_data()).case_compare("DEFAULT")) {
      output_mode_ = DEFAULT;
    } else if (0 == ObString(val->get_data_length(), val->get_data()).case_compare("ALL")) {
      output_mode_ = ALL;
    } else {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "output mode should be string default or all");
    }
  } else if (0 == str.case_compare(STOPWORDS_LIST_STR)) {
    ret = OB_NOT_SUPPORTED;
    LOG_USER_ERROR(OB_NOT_SUPPORTED, "stopwords");
  } else if (0 == str.case_compare(ADDITIONAL_ARGS_STR)) {
    if (ObJsonNodeType::J_ARRAY != val->json_type()) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "parser arguments");
    } else {
      ObString json_str;
      if (OB_FAIL(storage::ObFTParserJsonProps::tokenize_array_to_props_json(allocator_, val, json_str))) {
        ObSqlString message;
        message.append_fmt("format in %s form", ADDITIONAL_ARGS_STR);
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, message.ptr());
      } else {
        properties_ = json_str;
      }
    }
  } else {
    ret = OB_INVALID_ARGUMENT;
    ObSqlString message;
    message.append_fmt("config: %s", str.ptr());
    LOG_USER_ERROR(OB_INVALID_ARGUMENT, message.ptr());
  }
  return ret;
}

int ObExprTokenize::parse_param(const ObExpr &expr,
                                ObEvalCtx &ctx,
                                common::ObArenaAllocator &allocator,
                                TokenizeParam &param, storage::TokenizeSessionState *state)
{
  int ret = OB_SUCCESS;

  UNUSED(allocator);
  ObSQLSessionInfo *session = ctx.exec_ctx_.get_my_session();
  const uint32_t warnings = nullptr == session ? 0 : session->get_warnings_buffer().get_total_warning_count();
  param.key_.arg_count_ = expr.arg_cnt_;
  param.key_.sql_mode_ = nullptr == session ? 0 : session->get_sql_mode();

  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());

  if (OB_UNLIKELY(expr.arg_cnt_ < 1 || expr.arg_cnt_ > 3)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(parse_fulltext(expr, ctx, param))) {
  } else if (FALSE_IT(param.key_.collation_ = param.meta_.get_collation_type())) {
  } else if (OB_FAIL(parse_parser_name(expr, ctx, param, state))) {
  } else {
    // Preserve validation/evaluation order. Locator-backed options are never
    // keyed by locator bytes; their normal JSON validation remains in place.
    if (expr.arg_cnt_ == 3) {
      ObDatum *options = nullptr;
      if (OB_FAIL(expr.args_[2]->eval(ctx, options))) {
      } else {
        param.key_.options_null_ = options->is_null();
        param.key_.options_type_ = expr.args_[2]->datum_meta_.type_;
        param.key_.options_collation_ = expr.args_[2]->obj_meta_.get_collation_type();
        param.key_.cacheable_ = ob_is_string_type(param.key_.options_type_)
            && !ob_is_text_tc(param.key_.options_type_);
        if (param.key_.cacheable_ && !options->is_null()) {
          param.key_.options_ = options->get_string();
          param.key_.cacheable_ = param.key_.options_.length() <= 4096;
        }
      }
    }
    if (OB_SUCC(ret)) {
      const storage::TokenizeConfig *cached = nullptr == state ? nullptr : state->find(param.key_);
      if (nullptr != cached) {
        param.config_ = *cached;
        param.output_mode_ = static_cast<TokenizeParam::OUTPUT_MODE>(cached->output_mode_);
      } else if (OB_FAIL(parse_parser_properties(expr, ctx, temp_allocator, param))) {
      } else if (OB_FAIL(param.reform_parser_properties(param.properties_))) {
      } else { param.config_.output_mode_ = param.output_mode_; }
      if (OB_SUCC(ret) && OB_FAIL(param.try_load_dictionary_for_ik())) {
      } else if (OB_SUCC(ret) && nullptr == cached && nullptr != state
                 && (nullptr == session || warnings == session->get_warnings_buffer().get_total_warning_count())) {
        state->remember(param.key_, param.config_);
      }
    }
  }
  return ret;
}

int ObExprTokenize::construct_ft_parser_inner_name(const ObString &input_str, TokenizeParam &param)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(param.config_.parser_.init(input_str))) {
  } else if (OB_FAIL(param.config_.parser_.serialize_to_str(param.name_buffer_, sizeof(param.name_buffer_)))) {
  } else {
    param.parser_name_ = ObString::make_string(param.name_buffer_);
  }
  return ret;
}

int ObExprTokenize::calc_result_typeN(ObExprResType &type,
                                      ObExprResType *types,
                                      int64_t param_num,
                                      common::ObExprTypeCtx &type_ctx) const
{
  int ret = OB_SUCCESS;

  if (OB_UNLIKELY(param_num < 1 || param_num > 3)) {
    ret = OB_ERR_PARAM_SIZE;
    ObString expr_name(N_TOKENIZE);
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, expr_name.length(), expr_name.ptr());
  } else {
    // just okay
  }

  ObLength length = ObAccuracy::DDL_DEFAULT_ACCURACY[ObJsonType].get_length();

  if (OB_SUCC(ret)) {
    // set res type
    type.set_json();
    type.set_length(length); // keep consistent with other json expr, maybe calc it later.

    // param type set, skip charset after first param
    for (int64_t i = 1; OB_SUCC(ret) && i < param_num; ++i) {
      if (ob_is_string_type(types[i].get_type())) {
        if (types[i].get_charset_type() != CHARSET_UTF8MB4) {
          types[i].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
        }
      }
    }

    // handle param
    if (param_num >= 2) {
      types[1].set_varchar();
    }

    if (param_num >= 3) {
      if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types, 2, N_TOKENIZE))) {
      }
    }
  }

  return ret;
}

int ObExprTokenize::cg_expr(ObExprCGCtx &op_cg_ctx,
                            const ObRawExpr &raw_expr,
                            ObExpr &rt_expr) const
{
  int ret = OB_SUCCESS;
  CK((rt_expr.arg_cnt_ >= 1 && rt_expr.arg_cnt_ <= 3));
  if (OB_SUCC(ret)) {
    // do register
    rt_expr.eval_func_ = eval_tokenize;
  }
  return ret;
}

int ObExprTokenize::parse_fulltext(const ObExpr &expr, ObEvalCtx &ctx, TokenizeParam &param)
{
  int ret = OB_SUCCESS;

  ObDatum *fulltext_datum;

  if (OB_FAIL(expr.args_[0]->eval(ctx, fulltext_datum))) {
  } else {
    if (fulltext_datum->is_null()) {
      // do nothing, return empty result
      param.fulltext_ = ObString::make_empty_string();
    } else {
      param.fulltext_ = fulltext_datum->get_string();
    }
    param.meta_.set_varchar(); // as we hardcoded in fts_index
    param.meta_.set_collation_type(expr.args_[0]->obj_meta_.get_collation_type());
  }
  return ret;
}

int ObExprTokenize::parse_parser_name(const ObExpr &expr, ObEvalCtx &ctx, TokenizeParam &param,
                                      storage::TokenizeSessionState *state)
{
  int ret = OB_SUCCESS;
  ObDatum *parser_datum = nullptr;
  ObString raw_parser_name;

  if (expr.arg_cnt_ < 2) {
    raw_parser_name = ObString::make_string(OB_DEFAULT_FULLTEXT_PARSER_NAME);
  } else if (OB_FAIL(expr.args_[1]->eval(ctx, parser_datum))) {
  } else {
    if (parser_datum->is_null()) {
      raw_parser_name = ObString::make_string(OB_DEFAULT_FULLTEXT_PARSER_NAME);
    } else {
      ObString name = parser_datum->get_string();
      raw_parser_name = name.trim();
    }
    param.key_.parser_null_ = parser_datum->is_null();
    param.key_.parser_type_ = expr.args_[1]->datum_meta_.type_;
    param.key_.parser_collation_ = expr.args_[1]->obj_meta_.get_collation_type();
    param.key_.parser_ = parser_datum->is_null() ? raw_parser_name : parser_datum->get_string();
  }

  if (expr.arg_cnt_ < 2) { param.key_.parser_ = raw_parser_name; }
  if (OB_FAIL(ret)) {
    // already logged
  } else {
    const storage::TokenizeConfig *known = nullptr == state ? nullptr : state->find_parser(param.key_);
    if (nullptr == known) {
      ret = construct_ft_parser_inner_name(raw_parser_name, param);
    } else {
      param.config_.parser_ = known->parser_;
      ret = param.config_.parser_.serialize_to_str(param.name_buffer_, sizeof(param.name_buffer_));
      param.parser_name_ = ObString::make_string(param.name_buffer_);
    }
  }

  return ret;
}

int ObExprTokenize::parse_parser_properties(const ObExpr &expr,
                                            ObEvalCtx &ctx,
                                            MultimodeAlloctor &mm_alloc,
                                            TokenizeParam &param)
{
  int ret = OB_SUCCESS;
  ObIJsonBase *base = nullptr;

  if (expr.arg_cnt_ < 3) {
    // do nothing
  } else {
    bool is_null = false;
    if (OB_FAIL(ObJsonExprHelper::get_json_doc(expr, ctx, mm_alloc, 2, base, is_null))) {
    } else {
      if (ObJsonNodeType::J_ARRAY != base->json_type()) {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "parser args should be in an array.");
      } else {
        for (uint64_t i = 0; OB_SUCC(ret) && i < base->element_count(); ++i) {
          ObIJsonBase *node = nullptr;
          if (OB_FAIL(base->get_array_element(i, node))) {
          } else if (ObJsonNodeType::J_OBJECT != (node->json_type())) {
            ret = OB_INVALID_ARGUMENT;
          } else if (OB_FAIL(param.parse_json_param(node))) {
          }
        } // for
      }
    }
  }

  return ret;
}

int ObExprTokenize::TokenizeParam::reform_parser_properties(const ObString &properties)
{
  int ret = OB_SUCCESS;
  storage::ObFTParserJsonProps parser_properties;

  if (OB_FAIL(parser_properties.init())) {
  } else if (OB_FAIL(parser_properties.parse_from_valid_str(properties))) {
    LOG_USER_ERROR(OB_INVALID_ARGUMENT, "parser properties invalid.");
  } else if (OB_FAIL(parser_properties.rebuild_props_for_ddl(parser_name_,
                                                             ObCollationType::CS_TYPE_UTF8MB4_BIN,
                                                             true))) {
  } else if (OB_FAIL(config_.property_.parse_for_parser_helper(config_.parser_, parser_properties, false))) {
  }

  return ret;
}

int ObExprTokenize::TokenizeParam::try_load_dictionary_for_ik()
{
  int ret = OB_SUCCESS;
  bool need_to_load_dic = false;
  storage::ObDicLoaderHandle dic_loader_handle;
  if (OB_FAIL(share::ObFtsIndexBuilderUtil::check_need_to_load_dic(
          parser_name_, need_to_load_dic))) {
  } else if (need_to_load_dic) {
    if (OB_FAIL(storage::ObGenDicLoader::get_instance().get_dic_loader(
                    ObString::make_string(storage::ObFTSLiteral::PARSER_NAME_IK), // currently only ik, use parser_name_ without version suffix
                    ObCharset::charset_type_by_coll(meta_.get_collation_type()),
                    dic_loader_handle))) {
    } else if (OB_UNLIKELY(!dic_loader_handle.is_valid())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(dic_loader_handle.get_loader()->try_load_dictionary_in_trans())) {
    }
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
