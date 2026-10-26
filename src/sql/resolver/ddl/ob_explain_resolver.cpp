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

#define USING_LOG_PREFIX SQL_RESV
#include "sql/resolver/ddl/ob_explain_resolver.h"
#include "sql/resolver/ob_resolver.h"
#include "sql/parser/ob_parser.h"
#include "sql/engine/basic/file_sql.h"

using namespace oceanbase;
using namespace sql;
using namespace common;
const static int64_t EXPLAIN_FORMAT = 0;
const static int64_t EXPLAIN_DISPLAY_OPTION = 1;
const static int64_t EXPLAIN_INTO_TABLE = 2;
const static int64_t EXPLAIN_STMT_ID = 3;
const static int64_t EXPLAIN_CHILD_STMT = 4;
int ObExplainResolver::resolve(const ParseNode &parse_tree)
{
  int ret = OB_SUCCESS;
  if (parse_tree.num_child_ == 5 && parse_tree.children_[0] != nullptr && parse_tree.children_[0]->type_ == T_SHOW_COLUMNS && parse_tree.children_[4] != nullptr
      && parse_tree.children_[4]->type_ == T_SELECT) {
    // Preserve MySQL's DESCRIBE-as-EXPLAIN behavior for ordinary queries.
    bool has_file_table=false;
    std::vector<const ParseNode *> nodes{parse_tree.children_[4]};
    while (!nodes.empty() && !has_file_table) {
      const ParseNode *node=nodes.back(); nodes.pop_back();
      has_file_table=node->type_==T_TABLE_COLLECTION_EXPRESSION && node->num_child_==3 && node->value_==10;
      for (int i=0;i<node->num_child_;++i) if (node->children_[i]!=nullptr) nodes.push_back(node->children_[i]);
    }
    if (!has_file_table) {
      ParseNode original=parse_tree;
      ParseNode *children[5];
      for (int i=0;i<5;++i) children[i]=parse_tree.children_[i];
      children[0]=nullptr; original.children_=children;
      return resolve(original);
    }
    ObResolver resolver(params_);
    ObStmt *query = nullptr;
    OZ (resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT, *parse_tree.children_[4], query));
    if (OB_FAIL(ret)) return ret;
    if (query == nullptr || !query->is_select_stmt()) return OB_ERR_UNEXPECTED;
    const ObSelectStmt &select = *static_cast<ObSelectStmt *>(query);
    std::string sql;
    auto string_literal = [](const ObString &str) {
      static const char hex[]="0123456789abcdef";
      std::string text="CONVERT(X'";
      for (int64_t i=0;i<str.length();++i) { const unsigned char c=str.ptr()[i]; text+=hex[c>>4]; text+=hex[c&15]; }
      return text+"' USING utf8mb4)";
    };
    for (int64_t i=0;i<select.get_select_item_size();++i) {
      const SelectItem &item=select.get_select_item(i);
      const ObObjType type=item.expr_->get_data_type();
      const char *name=type==ObIntType ? "BIGINT" : type==ObTinyIntType ? "BOOLEAN" : type==ObDoubleType ? "DOUBLE" : type==ObDateType ? "DATE" : type==ObDateTimeType ? "DATETIME" : "VARCHAR";
      if (i>0) sql+=" UNION ALL ";
      sql+="SELECT "+string_literal(item.alias_name_.empty() ? item.expr_name_ : item.alias_name_)
          +" AS column_name, '"+name+"' AS column_type, '"+(item.expr_->is_not_null_for_read() ? "NO" : "YES")
          +"' AS `null`, NULL AS `key`, NULL AS `default`, NULL AS extra";
    }
    ObParser parser(*allocator_,session_info_->get_sql_mode(),session_info_->get_charsets4parser());
    ParseResult parsed;
    OZ (parser.parse(ObString(sql.size(),sql.data()),parsed));
    if (OB_SUCC(ret)) {
      ObResolver output_resolver(params_);
      OZ (output_resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT,*parsed.result_tree_->children_[0],query));
      if (OB_SUCC(ret)) set_basic_stmt(query);
    }
    return ret;
  }
  ObExplainStmt *explain_stmt = NULL;
  if (!(T_EXPLAIN == parse_tree.type_  && 5 == parse_tree.num_child_)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("invalid EXPLAIN syntax",
             "type", parse_tree.type_,
             "# of child", parse_tree.num_child_);
  } else if (NULL == (explain_stmt = create_stmt<ObExplainStmt>())) {
    ret = OB_SQL_RESOLVER_NO_MEMORY;
    LOG_WARN("failed to create explain stmt");
  } else {
    ParseNode *child_node = parse_tree.children_[EXPLAIN_CHILD_STMT];
    ObStmt *child_stmt = NULL;
    ObExplainDisplayOpt opt;
    opt.with_tree_line_ = true;
    if (OB_ISNULL(child_node)) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("empty parse tree for stmt");
    } else if (!(T_SELECT == child_node->type_
                 || T_DELETE == child_node->type_
                 || T_INSERT == child_node->type_
                 || T_UPDATE == child_node->type_
                 || T_REPLACE == child_node->type_)) {
      ret = OB_NOT_SUPPORTED;
      LOG_WARN("invalid stmt type for EXPLAIN", "type", child_node->type_);
      LOG_USER_ERROR(OB_NOT_SUPPORTED, "stmt type for EXPLAIN");
    } else {
      ObResolver resolver(params_);
      if (OB_FAIL(resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT,
                                   *child_node,
                                   child_stmt))) {
      } else if (OB_ISNULL(child_stmt)) {
        ret = OB_ERR_UNEXPECTED;
        LOG_WARN("failed to generate stmt for child stmt");
      } else {
        explain_stmt->set_explain_query_stmt(static_cast<ObDMLStmt *>(child_stmt));
        ParseNode *format = parse_tree.children_[EXPLAIN_FORMAT];
        if (NULL != format) {
          switch (format->type_) {
          case T_OUTLINE:
          {
            explain_stmt->set_explain_format(EXPLAIN_OUTLINE);
            opt.with_tree_line_ = true;
          } break;
          case T_EXTENDED:
          {
            explain_stmt->set_explain_format(EXPLAIN_EXTENDED);
            opt.with_tree_line_ = true;
          } break;
          case T_PARTITIONS:
          {
            explain_stmt->set_explain_format(EXPLAIN_PARTITIONS);
            opt.with_tree_line_ = true;
          } break;
          case T_TRADITIONAL:
          {
            explain_stmt->set_explain_format(EXPLAIN_TRADITIONAL);
            opt.with_tree_line_ = true;
          } break;
          case T_FORMAT_JSON:
          {
            explain_stmt->set_explain_format(EXPLAIN_FORMAT_JSON);
            opt.with_tree_line_ = false;
          } break;
          case T_BASIC: {
            explain_stmt->set_explain_format(EXPLAIN_BASIC);
            opt.with_tree_line_ = true;
            break;
          }
          case T_EXTENDED_NOADDR: {
            explain_stmt->set_explain_format(EXPLAIN_EXTENDED_NOADDR);
            opt.with_tree_line_ = true;
            break;
          }
          case T_PLANREGRESS: {
            explain_stmt->set_explain_format(EXPLAIN_PLANREGRESS);
            opt.with_tree_line_ = true;
            break;
          }
          default:
            ret = OB_ERROR;
            LOG_WARN("unknown explain format", "format", format->type_);
            break;
          }
        }
      }
    }
    ParseNode *opt_node = parse_tree.children_[EXPLAIN_DISPLAY_OPTION];
    if (OB_SUCC(ret) && NULL != opt_node) {
      switch (opt_node->type_) {
      case T_PRETTY_COLOR:
        opt.with_color_ = true;
        // pass
      case T_PRETTY:
        opt.with_tree_line_ = true;
        break;
      default:
        ret = OB_ERR_UNEXPECTED;
      }
    }
    if (OB_SUCC(ret)) {
      explain_stmt->set_display_opt(opt);
    }
    ParseNode *into_table_node = parse_tree.children_[EXPLAIN_INTO_TABLE];
    if (OB_SUCC(ret) && NULL != into_table_node) {
      ObString into_table(into_table_node->str_len_, into_table_node->str_value_);
      explain_stmt->set_into_table(into_table);
    }
    ParseNode *statement_id_node = parse_tree.children_[EXPLAIN_STMT_ID];
    if (OB_SUCC(ret) && NULL != statement_id_node) {
      ObString statement_id(statement_id_node->str_len_, statement_id_node->str_value_);
      explain_stmt->set_statement_id(statement_id);
    }
  }

  return ret;
}
