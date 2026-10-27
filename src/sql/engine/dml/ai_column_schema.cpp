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
#include "common/json_type/ob_json_parse.h"
#include "common/json_type/ob_json_tree.h"
#include "lib/worker.h"
#include "share/ob_server_struct.h"
#include "share/schema/ob_ai_model_mgr.h"
#include "sql/engine/dml/ai_column.h"
#include "sql/privilege_check/ob_ai_model_priv_util.h"
#include "sql/resolver/ddl/ob_alter_table_stmt.h"
#include "sql/session/ob_sql_session_info.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <set>

namespace oceanbase
{
using namespace common;
using namespace share::schema;
namespace sql
{
namespace
{
std::string text(const ObString &s)
{
  return std::string(s.ptr() == nullptr ? "" : s.ptr(), s.length());
}
std::string lower(std::string s)
{
  for (char &c : s)
    c = std::tolower(static_cast<unsigned char>(c));
  return s;
}
bool pure_input(const ParseNode *node)
{
  if (!node)
    return true;
  if (node->type_ == T_SELECT || node->type_ == T_QUESTIONMARK || node->type_ == T_SYSTEM_VARIABLE ||
      node->type_ == T_USER_VARIABLE_IDENTIFIER)
    return false;
  static const std::set<std::string> functions = {"concat",
                                                  "concat_ws",
                                                  "coalesce",
                                                  "ifnull",
                                                  "nullif",
                                                  "if",
                                                  "cast",
                                                  "convert",
                                                  "ai_prompt",
                                                  "json_object",
                                                  "json_array",
                                                  "json_extract",
                                                  "json_unquote",
                                                  "json_quote",
                                                  "json_set",
                                                  "json_merge_patch",
                                                  "lower",
                                                  "lcase",
                                                  "upper",
                                                  "ucase",
                                                  "trim",
                                                  "ltrim",
                                                  "rtrim",
                                                  "replace",
                                                  "substring",
                                                  "substr",
                                                  "left",
                                                  "right",
                                                  "length",
                                                  "char_length",
                                                  "character_length",
                                                  "abs",
                                                  "ceil",
                                                  "ceiling",
                                                  "floor",
                                                  "round",
                                                  "truncate",
                                                  "greatest",
                                                  "least",
                                                  "date_format",
                                                  "date",
                                                  "datetime"};
  if (node->type_ == T_FUN_SYS)
  {
    if (node->num_child_ != 2 || !node->children_[0])
      return false;
    auto *name = node->children_[0];
    if (!functions.count(lower(std::string(name->str_value_, name->str_len_))))
      return false;
  }
  else
  {
    std::string type = get_type_name(node->type_);
    const std::string prefix = "T_FUN_SYS_";
    if (type.compare(0, prefix.size(), prefix) == 0 && !functions.count(lower(type.substr(prefix.size()))))
      return false;
    if (type.find("UDF") != std::string::npos)
      return false;
  }
  for (int64_t i = 0; i < node->num_child_; ++i)
    if (!pure_input(node->children_[i]))
      return false;
  return true;
}
int check_model(const ParseNode *expression, bool embedding, ObIAllocator &allocator)
{
  int ret = OB_SUCCESS;
  if (expression->type_ != T_FUN_SYS || expression->num_child_ != 2 || !expression->children_[1])
    return OB_NOT_SUPPORTED;
  auto *args = expression->children_[1];
  if (args->num_child_ < 2 || !args->children_[0] || args->children_[0]->type_ != T_VARCHAR)
    return OB_NOT_SUPPORTED;
  for (int64_t i = 1; i < args->num_child_; ++i)
    if (!pure_input(args->children_[i]))
      return OB_NOT_SUPPORTED;
  auto *model = args->children_[0];
  ObString name(model->str_len_, model->str_value_);
  ObSchemaGetterGuard guard;
  const ObAiModelSchema *schema = nullptr;
  if (!GCTX.schema_service_)
    return OB_NOT_INIT;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
    return ret;
  if (OB_FAIL(guard.get_ai_model_schema(name, schema)))
    return ret;
  if (!schema)
  {
    ret = OB_AI_FUNC_MODEL_NOT_FOUND;
    LOG_USER_ERROR(OB_AI_FUNC_MODEL_NOT_FOUND, name.length(), name.ptr());
    return ret;
  }
  if (schema->get_type() !=
      (embedding ? share::EndpointType::DENSE_EMBEDDING : share::EndpointType::COMPLETION))
    return OB_NOT_SUPPORTED;
  auto *session = THIS_WORKER.get_session();
  if (session && !session->is_inner())
  {
    ObSessionPrivInfo privileges;
    bool allowed = false;
    ObAIServiceEndpointPrivUtil access(guard);
    if (OB_FAIL(guard.get_session_priv_info(session->get_priv_user_id(), session->get_database_name(),
                                            privileges)))
    {
    }
    else if (OB_FAIL(access.check_access_ai_model_priv(allocator, privileges, allowed)))
    {
    }
    else if (!allowed)
    {
      ret = OB_ERR_NO_PRIVILEGE;
      LOG_USER_ERROR(OB_ERR_NO_PRIVILEGE, "access ai model");
    }
  }
  return ret;
}
void collect_dependencies(const ParseNode *node, std::vector<std::string> &out)
{
  if (node == nullptr)
    return;
  if (node->type_ == T_COLUMN_REF && node->num_child_ == 3 && node->children_[2] != nullptr)
  {
    auto *name = node->children_[2];
    std::string value(name->str_value_, name->str_len_);
    if (std::find(out.begin(), out.end(), value) == out.end())
      out.push_back(value);
  }
  else
  {
    for (int64_t i = 0; i < node->num_child_; ++i)
      collect_dependencies(node->children_[i], out);
  }
}
} // namespace
std::string AiColumnInfo::quote_json(const std::string &s)
{
  static const char hex[] = "0123456789abcdef";
  std::string out = "\"";
  for (unsigned char c : s)
  {
    if (c == '\\' || c == '"')
    {
      out += '\\';
      out += c;
    }
    else if (c < 32)
    {
      out += "\\u00";
      out += hex[c >> 4];
      out += hex[c & 15];
    }
    else
      out += c;
  }
  return out + '"';
}
std::string AiColumnInfo::quote_sql(const std::string &s)
{
  // Hex literals are independent of NO_BACKSLASH_ESCAPES and connection encoding.
  static const char hex[] = "0123456789abcdef";
  std::string out = "CONVERT(X'";
  for (unsigned char c : s)
  {
    out += hex[c >> 4];
    out += hex[c & 15];
  }
  return out + "' USING utf8mb4)";
}
std::string AiColumnInfo::quote_name(const std::string &s)
{
  std::string out = "`";
  for (char c : s)
  {
    out += c;
    if (c == '`')
      out += c;
  }
  return out + '`';
}
std::vector<std::string> AiColumnInfo::arguments(const std::string &s)
{
  std::vector<std::string> out;
  size_t start = s.find('(');
  if (start == std::string::npos)
    return out;
  ++start;
  int depth = 0;
  char quote = 0;
  for (size_t i = start; i < s.size(); ++i)
  {
    char c = s[i];
    if (quote)
    {
      if (c == '\\' && quote != '`')
        ++i;
      else if (c == quote)
      {
        if (i + 1 < s.size() && s[i + 1] == quote)
          ++i;
        else
          quote = 0;
      }
    }
    else if (c == '\'' || c == '"' || c == '`')
      quote = c;
    else if (c == '(')
      ++depth;
    else if (c == ')' && depth-- == 0)
    {
      out.push_back(s.substr(start, i - start));
      break;
    }
    else if (c == ',' && depth == 0)
    {
      out.push_back(s.substr(start, i - start));
      start = i + 1;
    }
  }
  return out;
}
std::string AiColumnInfo::hidden_name(uint64_t id, const char *kind)
{
  return "__ai_" + std::to_string(id) + "_" + kind;
}
std::string AiColumnInfo::encode() const
{
  std::string normalized = expression;
  if (!embedding && !system_prompt.empty())
  {
    auto args = arguments(expression);
    if (args.size() >= 2)
    {
      std::string config = args.size() > 2 ? args[2] : "JSON_OBJECT()";
      normalized = "AI_COMPLETE(" + args[0] + "," + args[1] + ",JSON_SET(COALESCE(" + config +
                   ",JSON_OBJECT()),'$.system_prompt','" + system_prompt + "'))";
    }
  }
  std::string s = "{\"version\":1,\"source\":" + quote_json(expression) +
                  ",\"expr\":" + quote_json(normalized) + ",\"system\":" + quote_json(system_prompt) +
                  ",\"max_retries\":" + std::to_string(max_retries) +
                  ",\"state\":" + std::to_string(state_id) + ",\"request\":" + std::to_string(request_id) +
                  ",\"spec\":" + std::to_string(spec_id) +
                  ",\"embedding\":" + (embedding ? "true" : "false") + ",\"dependencies\":[";
  for (size_t i = 0; i < dependencies.size(); ++i)
  {
    if (i)
      s += ',';
    s += quote_json(dependencies[i]);
  }
  return s + "]}";
}
int AiColumnInfo::load(ObIAllocator &allocator, const ObString &s)
{
  int ret = OB_SUCCESS;
  ObJsonNode *root = nullptr;
  if (OB_FAIL(ObJsonParser::get_tree(&allocator, s.ptr(), s.length(), root)))
  {
  }
  else if (root == nullptr || root->json_type() != ObJsonNodeType::J_OBJECT)
    ret = OB_INVALID_DATA;
  else
  {
    auto &obj = *static_cast<ObJsonObject *>(root);
    auto string_value = [&](const char *key, std::string &v)
    {
      auto *n = obj.get_value(key);
      if (!n || n->json_type() != ObJsonNodeType::J_STRING)
        ret = OB_INVALID_DATA;
      else
        v.assign(n->get_data(), n->get_data_length());
    };
    auto integer = [&](const char *key) -> int64_t
    {
      auto *n = obj.get_value(key);
      return n ? n->get_int() : 0;
    };
    string_value(obj.get_value("source") ? "source" : "expr", expression);
    string_value("system", system_prompt);
    max_retries = integer("max_retries");
    state_id = integer("state");
    request_id = integer("request");
    spec_id = integer("spec");
    auto *emb = obj.get_value("embedding");
    embedding = emb && emb->get_boolean();
    auto *deps = obj.get_value("dependencies");
    dependencies.clear();
    if (!deps || deps->json_type() != ObJsonNodeType::J_ARRAY)
      ret = OB_INVALID_DATA;
    else
      for (uint64_t i = 0; i < deps->element_count(); ++i)
      {
        auto *n = static_cast<ObJsonArray *>(deps)->get_value(i);
        if (!n || n->json_type() != ObJsonNodeType::J_STRING)
          ret = OB_INVALID_DATA;
        else
          dependencies.emplace_back(n->get_data(), n->get_data_length());
      }
  }
  return ret;
}
int AiColumnSchema::resolve(ObColumnSchemaV2 &column, const ParseNode &node, ObIAllocator &allocator)
{
  int ret = OB_SUCCESS;
  AiColumnInfo info;
  if (node.num_child_ != 2 || node.children_[0] == nullptr || column.is_ai_column())
    ret = OB_INVALID_ARGUMENT;
  else
  {
    const auto *expr = node.children_[0];
    info.expression.assign(expr->str_value_, expr->str_len_);
    std::string fn = lower(info.expression.substr(0, info.expression.find('(')));
    fn.erase(std::remove_if(fn.begin(), fn.end(), [](unsigned char c) { return std::isspace(c); }), fn.end());
    info.embedding = fn == "ai_embed";
    auto args = AiColumnInfo::arguments(info.expression);
    if ((fn != "ai_complete" && fn != "ai_embed") || args.size() < 2 || args.size() > 3)
    {
      ret = OB_NOT_SUPPORTED;
    }
    else if (info.embedding != column.is_collection())
      ret = OB_NOT_SUPPORTED;
    if (OB_SUCC(ret) && info.embedding &&
        (column.get_extended_type_info().empty() ||
         lower(text(column.get_extended_type_info().at(0))).find("vector(") != 0))
      ret = OB_NOT_SUPPORTED;
    if (OB_SUCC(ret))
      ret = check_model(expr, info.embedding, allocator);
    collect_dependencies(expr, info.dependencies);
    if (column.is_json())
      info.system_prompt = "Return exactly one valid JSON value. Do not use markdown or code fences.";
    else if (ob_is_integer_type(column.get_data_type()))
      info.system_prompt = "Return exactly one base-10 integer, with no other text.";
    else if (ob_is_numeric_type(column.get_data_type()))
      info.system_prompt = "Return exactly one finite decimal number, with no other text.";
    else if (!column.is_string_type() && !column.is_collection())
      ret = OB_NOT_SUPPORTED;
    auto *options = node.children_[1];
    bool seen_mode = false, seen_retries = false;
    for (int64_t i = 0; OB_SUCC(ret) && options && i < options->num_child_; ++i)
    {
      auto *option = options->children_[i];
      if (!option || option->num_child_ != 2 || !option->children_[0] || !option->children_[1])
      {
        ret = OB_INVALID_ARGUMENT;
        break;
      }
      auto *key = option->children_[0], *value = option->children_[1];
      std::string name = lower(std::string(key->str_value_, key->str_len_));
      if (name == "sync_mode" && !seen_mode)
      {
        seen_mode = true;
        if (value->type_ != T_VARCHAR || lower(std::string(value->str_value_, value->str_len_)) != "async")
          ret = OB_NOT_SUPPORTED;
      }
      else if (name == "max_retries" && !seen_retries)
      {
        seen_retries = true;
        if (value->type_ != T_INT || value->value_ < 0 || value->value_ > INT32_MAX)
          ret = OB_INVALID_ARGUMENT;
        else
          info.max_retries = value->value_;
      }
      else
        ret = OB_NOT_SUPPORTED;
    }
    if (info.embedding && args.size() >= 3)
    {
      const std::string &dim = text(column.get_extended_type_info().at(0));
      size_t begin = dim.find('('), end = dim.find(')', begin);
      int64_t expected = begin == std::string::npos
                             ? 0
                             : std::strtoll(dim.substr(begin + 1, end - begin - 1).c_str(), nullptr, 10);
      char *tail = nullptr;
      int64_t actual = std::strtoll(args[2].c_str(), &tail, 10);
      while (tail && std::isspace(static_cast<unsigned char>(*tail)))
        ++tail;
      if (!tail || *tail || actual != expected)
      {
        ret = OB_ERR_INVALID_VECTOR_DIM;
        LOG_USER_ERROR(OB_ERR_INVALID_VECTOR_DIM, static_cast<unsigned>(expected),
                       static_cast<unsigned>(actual));
      }
    }
    if (OB_SUCC(ret))
    {
      auto s = info.encode();
      ret = column.set_ai_column_info(ObString(s.size(), s.data()));
    }
  }
  if (ret == OB_NOT_SUPPORTED)
    LOG_USER_ERROR(OB_NOT_SUPPORTED, "AI column definition");
  return ret;
}
bool AiColumnSchema::has_ai_columns(const ObTableSchema &table)
{
  for (auto it = table.column_begin(); it != table.column_end(); ++it)
    if ((*it)->is_ai_column())
      return true;
  return false;
}
int AiColumnSchema::validate(const ObColumnSchemaV2 &column, const ObTableSchema &table)
{
  int ret = OB_SUCCESS;
  ObArenaAllocator allocator;
  AiColumnInfo info;
  if (!column.is_nullable() || column.is_rowkey_column() || column.is_autoincrement() ||
      column.is_generated_column())
    return OB_NOT_SUPPORTED;
  if (OB_FAIL(info.load(allocator, column.get_ai_column_info())))
  {
  }
  else
    for (auto &name : info.dependencies)
    {
      auto *dep = table.get_column_schema(ObString(name.size(), name.data()));
      if (!dep)
      {
        ret = OB_ERR_BAD_FIELD_ERROR;
        LOG_USER_ERROR(OB_ERR_BAD_FIELD_ERROR, static_cast<int>(name.size()), name.data(),
                       static_cast<int>(strlen("AI column expression")), "AI column expression");
        break;
      }
      if (dep->get_column_id() == column.get_column_id() || dep->is_ai_column() ||
          dep->is_generated_column() || dep->is_hidden())
      {
        ret = OB_NOT_SUPPORTED;
        break;
      }
    }
  if (OB_SUCC(ret) && info.embedding)
  {
    auto args = AiColumnInfo::arguments(info.expression);
    if (args.size() == 3 && !column.get_extended_type_info().empty())
    {
      std::string type = text(column.get_extended_type_info().at(0));
      const size_t begin = type.find('(');
      const int64_t expected =
          begin == std::string::npos ? 0 : std::strtoll(type.c_str() + begin + 1, nullptr, 10);
      const int64_t actual = std::strtoll(args[2].c_str(), nullptr, 10);
      if (expected != actual)
      {
        ret = OB_ERR_INVALID_VECTOR_DIM;
        LOG_USER_ERROR(OB_ERR_INVALID_VECTOR_DIM, static_cast<unsigned>(expected),
                       static_cast<unsigned>(actual));
      }
    }
  }
  return ret;
}
int AiColumnSchema::prepare_modify(ObColumnSchemaV2 &column, const ObColumnSchemaV2 &origin,
                                   const ObTableSchema &table)
{
  int ret = OB_SUCCESS;
  ObArenaAllocator allocator;
  AiColumnInfo info, old;
  if (!column.is_ai_column() && !origin.is_ai_column())
    return ret;
  if (!origin.is_ai_column())
  {
    for (auto it = table.column_begin(); it != table.column_end(); ++it)
    {
      if (!(*it)->is_ai_column())
        continue;
      AiColumnInfo dependent;
      if (OB_FAIL(dependent.load(allocator, (*it)->get_ai_column_info())))
        return ret;
      for (const auto &name : dependent.dependencies)
      {
        if (column.get_column_name_str().case_compare(ObString(name.size(), name.data())) == 0)
          return OB_NOT_SUPPORTED;
      }
    }
  }
  if (origin.is_ai_column() && OB_FAIL(old.load(allocator, origin.get_ai_column_info())))
    return ret;
  if (column.is_ai_column())
  {
    if (OB_FAIL(info.load(allocator, column.get_ai_column_info())))
      return ret;
  }
  else
    info = old;
  if (origin.is_ai_column())
  {
    info.state_id = old.state_id;
    info.request_id = old.request_id;
    info.spec_id = old.spec_id;
  }
  if (info.embedding != column.is_collection())
    return OB_NOT_SUPPORTED;
  if (column.is_json())
    info.system_prompt = "Return exactly one valid JSON value. Do not use markdown or code fences.";
  else if (ob_is_integer_type(column.get_data_type()))
    info.system_prompt = "Return exactly one base-10 integer, with no other text.";
  else if (ob_is_numeric_type(column.get_data_type()))
    info.system_prompt = "Return exactly one finite decimal number, with no other text.";
  else if (column.is_string_type() || column.is_collection())
    info.system_prompt.clear();
  else
    return OB_NOT_SUPPORTED;
  auto encoded = info.encode();
  if (OB_FAIL(column.set_ai_column_info(ObString(encoded.size(), encoded.data()))))
    return ret;
  return validate(column, table);
}
int AiColumnSchema::add_hidden(ObColumnSchemaV2 &column, ObTableSchema &table, uint64_t &last_id)
{
  int ret = OB_SUCCESS;
  ObArenaAllocator allocator;
  AiColumnInfo info;
  if (OB_FAIL(info.load(allocator, column.get_ai_column_info())))
    return ret;
  uint64_t *ids[] = {&info.state_id, &info.request_id, &info.spec_id};
  const char *kinds[] = {"state", "request", "spec"};
  for (int i = 0; OB_SUCC(ret) && i < 3; ++i)
  {
    ObColumnSchemaV2 hidden;
    *ids[i] = ++last_id;
    hidden.set_column_id(last_id);
    hidden.set_table_id(table.get_table_id());
    hidden.set_is_hidden(true);
    hidden.set_nullable(true);
    hidden.set_data_type(i == 0 ? ObIntType : ObVarcharType);
    if (i != 0)
      hidden.set_data_length(i == 1 ? 64 : 256);
    hidden.set_collation_type(CS_TYPE_UTF8MB4_BIN);
    hidden.set_charset_type(CHARSET_UTF8MB4);
    std::string name = AiColumnInfo::hidden_name(column.get_column_id(), kinds[i]);
    if (OB_FAIL(hidden.set_column_name(name.c_str())))
    {
    }
    else if (OB_FAIL(table.add_column(hidden)))
    {
    }
  }
  if (OB_SUCC(ret))
  {
    auto s = info.encode();
    ret = column.set_ai_column_info(ObString(s.size(), s.data()));
  }
  return ret;
}
int AiColumnSchema::finish(ObTableSchema &table, uint64_t &last_id)
{
  int ret = OB_SUCCESS;
  std::vector<uint64_t> ids;
  for (auto it = table.column_begin(); it != table.column_end(); ++it)
    if ((*it)->is_ai_column())
      ids.push_back((*it)->get_column_id());
  for (uint64_t id : ids)
  {
    auto *column = table.get_column_schema(id);
    if (OB_FAIL(validate(*column, table)))
      break;
    if (OB_FAIL(add_hidden(*column, table, last_id)))
      break;
  }
  table.set_max_used_column_id(last_id);
  return ret;
}
} // namespace sql
} // namespace oceanbase
