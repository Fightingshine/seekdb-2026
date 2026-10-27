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
#include "common/mysqlclient/ob_mysql_transaction.h"
#include "lib/random/ob_random.h"
#include "observer/ob_inner_sql_connection.h"
#include "share/ob_server_struct.h"
#include "sql/engine/dml/ai_column.h"
#include "sql/engine/dml/ob_dml_ctx_define.h"
#include "sql/engine/dml/ob_table_modify_op.h"
#include "sql/engine/expr/ob_expr_lob_utils.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/session/ob_sql_session_info.h"
#include <atomic>
#include <cctype>
#include <cstring>
#include <map>
#include <openssl/sha.h>

namespace oceanbase
{
using namespace common;
using namespace share::schema;
using namespace observer;
namespace sql
{
namespace
{
using Info = AiColumnInfo;
std::string s11_text(const ObString &s)
{
  return std::string(s.ptr() ? s.ptr() : "", s.length());
}
ObString s11_str(const std::string &s)
{
  return ObString(s.size(), s.data());
}
std::string s11_token()
{
  static std::atomic<uint64_t> counter{0};
  return std::to_string(ObTimeUtility::current_time()) + "-" + std::to_string(++counter) + "-" +
         std::to_string(ObRandom::rand(0, INT64_MAX));
}
std::string s11_digest(const std::string &s)
{
  unsigned char result[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char *>(s.data()), s.size(), result);
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : result)
  {
    out += digits[c >> 4];
    out += digits[c & 15];
  }
  return out;
}
// Only identifier tokens are substituted; string literals and function names are preserved.
std::string s11_bind(const std::string &expr, const std::map<std::string, std::string> &values,
                     bool unquoted_only = false)
{
  std::string out;
  for (size_t i = 0; i < expr.size();)
  {
    char c = expr[i];
    if (c == '\'' || c == '"')
    {
      char q = c;
      size_t start = i++;
      while (i < expr.size())
      {
        char x = expr[i++];
        if (x == '\\' && i < expr.size())
          ++i;
        else if (x == q)
        {
          if (i < expr.size() && expr[i] == q)
            ++i;
          else
            break;
        }
      }
      out += expr.substr(start, i - start);
    }
    else if (c == '`' || std::isalpha(static_cast<unsigned char>(c)) || c == '_' ||
             static_cast<unsigned char>(c) >= 128)
    {
      bool quoted = c == '`';
      size_t start = i;
      std::string name;
      if (quoted)
      {
        ++i;
        while (i < expr.size())
        {
          char x = expr[i++];
          if (x == '`')
          {
            if (i < expr.size() && expr[i] == '`')
              ++i;
            else
              break;
          }
          name += x;
        }
      }
      else
      {
        while (i < expr.size() && (std::isalnum(static_cast<unsigned char>(expr[i])) || expr[i] == '_' ||
                                   expr[i] == '$' || static_cast<unsigned char>(expr[i]) >= 128))
          name += expr[i++];
      }
      size_t next = i;
      while (next < expr.size() && std::isspace(static_cast<unsigned char>(expr[next])))
        ++next;
      for (char &x : name)
        x = std::tolower(static_cast<unsigned char>(x));
      auto it = values.find(name);
      out += (it != values.end() && (!unquoted_only || !quoted) &&
              (quoted || next == expr.size() || expr[next] != '('))
                 ? it->second
                 : expr.substr(start, i - start);
    }
    else
    {
      out += c;
      ++i;
    }
  }
  return out;
}
int s11_write(sqlclient::ObISQLConnection &conn, const std::string &sql)
{
  int ret = OB_SUCCESS;
  auto *inner = sql::as_inner_sql_connection(&conn);
  if (!inner)
    return OB_ERR_UNEXPECTED;
  ObSQLSessionInfo::StmtSavedValue session;
  ObIInnerSQLConnection::SavedValue saved;
  const bool nested = static_cast<ObInnerSQLConnection &>(conn).get_session().has_start_stmt();
  if (nested && OB_FAIL(inner->begin_nested_session(session, saved, false)))
    return ret;
  int64_t affected = 0;
  ret = conn.execute_write(s11_str(sql), affected);
  int restore = nested ? inner->end_nested_session(session, saved) : OB_SUCCESS;
  return OB_SUCC(ret) ? restore : ret;
}
int s11_read_scalar(sqlclient::ObISQLConnection &conn, const std::string &sql, std::string &value)
{
  int ret = OB_SUCCESS;
  auto *inner = sql::as_inner_sql_connection(&conn);
  if (!inner)
    return OB_ERR_UNEXPECTED;
  ObSQLSessionInfo::StmtSavedValue session;
  ObIInnerSQLConnection::SavedValue saved;
  const bool nested = static_cast<ObInnerSQLConnection &>(conn).get_session().has_start_stmt();
  if (nested && OB_FAIL(inner->begin_nested_session(session, saved, false)))
    return ret;
  {
    ObISQLClient::ReadResult result;
    if (OB_FAIL(conn.execute_read(s11_str(sql), result)))
    {
    }
    else if (!result.get_result())
      ret = OB_ERR_UNEXPECTED;
    else if (OB_FAIL(result.get_result()->next()))
    {
    }
    else
    {
      ObString str;
      if (OB_FAIL(result.get_result()->get_varchar(int64_t(0), str)))
      {
      }
      else
        value = s11_text(str);
    }
  }
  int restore = nested ? inner->end_nested_session(session, saved) : OB_SUCCESS;
  return OB_SUCC(ret) ? restore : ret;
}
int s11_literal(ObExpr &expr, ObEvalCtx &ctx, ObIAllocator &allocator, std::string &out, ObObj &value)
{
  int ret = OB_SUCCESS;
  ObDatum *datum = nullptr;
  if (OB_FAIL(expr.eval(ctx, datum)))
  {
  }
  else if (OB_FAIL(datum->to_obj(value, expr.obj_meta_)))
  {
  }
  else if (datum->is_null())
    out = "NULL";
  else if (ob_is_string_type(expr.datum_meta_.type_))
  {
    ObString str;
    if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *datum, expr.datum_meta_,
                                                          expr.obj_meta_.has_lob_header(), str)))
    {
    }
    else
    {
      out = Info::quote_sql(s11_text(str));
    }
  }
  else
  {
    const int64_t size =
        std::min<int64_t>(2 * 1024 * 1024, std::max<int64_t>(512, value.get_deep_copy_size() * 2 + 128));
    char *buf = static_cast<char *>(allocator.alloc(size));
    int64_t pos = 0;
    if (!buf)
      ret = OB_ALLOCATE_MEMORY_FAILED;
    else if (OB_FAIL(value.print_sql_literal(buf, size, pos)))
    {
    }
    else
      out.assign(buf, pos);
  }
  return ret;
}
int s11_set(ObExpr &expr, ObEvalCtx &ctx, const ObObj &value)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(expr.locate_datum_for_write(ctx).from_obj(value)))
  {
  }
  else
    expr.set_evaluated_flag(ctx);
  return ret;
}
} // namespace

AiColumnAccessGuard::AiColumnAccessGuard(ObSQLSessionInfo &session, int mode)
    : session_(session), saved_(session.ai_column_access_mode())
{
  session_.set_ai_column_access_mode(mode);
}
AiColumnAccessGuard::~AiColumnAccessGuard()
{
  session_.set_ai_column_access_mode(saved_);
}

int AiColumnDml::before_row(const ObDMLBaseCtDef &ctdef, ObTableModifyOp &op, int event, bool after_write)
{
  int ret = OB_SUCCESS;
  ObExecContext &ctx = op.get_exec_ctx();
  auto *session = ctx.get_my_session();
  if (!ctdef.has_ai_columns_ || !ctdef.is_primary_index_ || !session || session->is_inner() ||
      session->ai_column_access_mode() == 2)
    return ret;
  if (event == 3 && !after_write)
    return OB_SUCCESS;
  ObSchemaGetterGuard guard;
  const ObTableSchema *table = nullptr;
  if (!GCTX.schema_service_)
    return OB_ERR_UNEXPECTED;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
    return ret;
  if (OB_FAIL(guard.get_table_schema(ctdef.das_base_ctdef_.index_tid_, table)))
    return ret;
  if (!table || !AiColumnSchema::has_ai_columns(*table))
    return ret;
  ObArenaAllocator allocator("AiColumnRow");
  auto &eval = op.get_eval_ctx();
  std::map<uint64_t, int64_t> positions;
  std::map<std::string, std::string> values;
  std::map<uint64_t, ObObj> new_values, old_values;
  for (int64_t i = 0; OB_SUCC(ret) && i < ctdef.column_ids_.count(); ++i)
  {
    uint64_t id = ctdef.column_ids_.at(i);
    positions[id] = i;
    auto *col = table->get_column_schema(id);
    if (!col)
      continue;
    std::string literal;
    if (event != 3 && i < ctdef.new_row_.count())
    {
      ObObj value, copy;
      if (col->is_ai_column() || col->is_hidden())
      {
        ObDatum *datum = nullptr;
        if (OB_FAIL(ctdef.new_row_.at(i)->eval(eval, datum)))
          break;
        if (OB_FAIL(datum->to_obj(value, ctdef.new_row_.at(i)->obj_meta_)))
          break;
      }
      else if (OB_FAIL(s11_literal(*ctdef.new_row_.at(i), eval, allocator, literal, value)))
        break;
      if (OB_FAIL(deep_copy_obj(after_write ? static_cast<ObIAllocator &>(allocator) : ctx.get_allocator(),
                                value, copy)))
        break;
      new_values[id] = copy;
      std::string name = s11_text(col->get_column_name_str());
      for (char &c : name)
        c = std::tolower(static_cast<unsigned char>(c));
      values[name] = literal;
    }
    if (event != 1 && i < ctdef.old_row_.count())
    {
      ObObj value, copy;
      if (col->is_ai_column() || col->is_hidden())
      {
        ObDatum *datum = nullptr;
        if (OB_FAIL(ctdef.old_row_.at(i)->eval(eval, datum)))
          break;
        if (OB_FAIL(datum->to_obj(value, ctdef.old_row_.at(i)->obj_meta_)))
          break;
      }
      else if (OB_FAIL(s11_literal(*ctdef.old_row_.at(i), eval, allocator, literal, value)))
        break;
      if (OB_FAIL(deep_copy_obj(after_write ? static_cast<ObIAllocator &>(allocator) : ctx.get_allocator(),
                                value, copy)))
        break;
      old_values[id] = copy;
    }
  }
  std::string predicate, old_predicate;
  const auto &keys = table->get_rowkey_info();
  for (int64_t i = 0; OB_SUCC(ret) && i < keys.get_size(); ++i)
  {
    uint64_t id = 0;
    if (OB_FAIL(keys.get_column_id(i, id)))
      break;
    auto it = positions.find(id);
    auto *col = table->get_column_schema(id);
    if (it == positions.end() || !col)
    {
      ret = OB_ERR_UNEXPECTED;
      break;
    }
    if (i)
    {
      predicate += " AND ";
      old_predicate += " AND ";
    }
    std::string literal;
    ObObj ignored;
    if (event != 3 && OB_FAIL(s11_literal(*ctdef.new_row_.at(it->second), eval, allocator, literal, ignored)))
      break;
    predicate += Info::quote_name(s11_text(col->get_column_name_str())) + " = " + literal;
    if (event != 1 && OB_FAIL(s11_literal(*ctdef.old_row_.at(it->second), eval, allocator, literal, ignored)))
      break;
    old_predicate += Info::quote_name(s11_text(col->get_column_name_str())) + " = " + literal;
  }
  if (OB_FAIL(ret))
    return ret;
  sqlclient::ObISQLConnectionGuard connection;
  if (after_write &&
      OB_FAIL(ObInnerSQLConnection::create_spi_connection_with_external_session(session, connection)))
    return ret;
  AiColumnAccessGuard internal(*session, 2);
  const std::string prefix = "table_id=" + std::to_string(table->get_table_id()) + " AND rowkey_hash=";
  if (after_write && (event == 3 || (event == 2 && predicate != old_predicate)))
  {
    ret = s11_write(*connection, "DELETE FROM oceanbase.__all_ai_column_task WHERE " + prefix +
                                     Info::quote_sql(s11_digest(old_predicate)));
  }
  if (event == 3 || OB_FAIL(ret))
    return ret;
  std::string request = s11_token();
  bool primary_key_changed = event == 2 && predicate != old_predicate;
  for (auto it = table->column_begin(); OB_SUCC(ret) && it != table->column_end(); ++it)
  {
    auto &column = **it;
    if (!column.is_ai_column())
      continue;
    AiColumnInfo info;
    if (OB_FAIL(info.load(allocator, column.get_ai_column_info())))
      break;
    bool changed = event == 1 || primary_key_changed;
    for (auto &name : info.dependencies)
    {
      auto *dep = table->get_column_schema(s11_str(name));
      if (!dep)
      {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
      auto n = new_values.find(dep->get_column_id()), o = old_values.find(dep->get_column_id());
      if (n != new_values.end() && o != old_values.end() && !n->second.strict_equal(o->second))
        changed = true;
    }
    // RETRY updates only the hidden request token; generated assignments retain old results.
    if (event == 2)
    {
      auto n = new_values.find(info.request_id), o = old_values.find(info.request_id);
      if (n != new_values.end() && o != old_values.end() && !n->second.strict_equal(o->second))
        changed = true;
    }
    if (!changed || OB_FAIL(ret))
      continue;
    uint64_t required[] = {column.get_column_id(), info.state_id, info.request_id, info.spec_id};
    for (uint64_t id : required)
      if (positions.find(id) == positions.end())
      {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
    if (OB_FAIL(ret))
      break;
    if (after_write)
    {
      auto request_value = new_values.find(info.request_id);
      if (request_value == new_values.end() || request_value->second.is_null())
      {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
      request = s11_text(request_value->second.get_string());
    }
    if (after_write)
    {
      auto args = Info::arguments(info.expression);
      if (args.size() < 2)
      {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
      std::string cfg = (!info.embedding && args.size() > 2) ? s11_bind(args[2], values) : "NULL";
      std::string spec = Info::quote_json(s11_text(
          column.get_extended_type_info().count() ? column.get_extended_type_info().at(0) : ObString()));
      std::string prompt = s11_bind(args[1], values);
      if (info.embedding)
        prompt = "CAST(" + prompt + " AS CHAR CHARACTER SET utf8mb4)";
      std::string sql = "SELECT CAST(JSON_OBJECT('model'," + s11_bind(args[0], values) + ",'prompt'," +
                        prompt + ",'config'," + cfg + ",'system'," + Info::quote_sql(info.system_prompt) +
                        ",'embedding'," + (info.embedding ? "true" : "false") + ",'type'," +
                        std::to_string(column.get_data_type()) + ",'spec'," + Info::quote_sql(spec) +
                        ") AS CHAR)";
      std::string payload;
      if (OB_FAIL(s11_read_scalar(*connection, sql, payload)))
        break;
      std::string task =
          "REPLACE INTO "
          "oceanbase.__all_ai_column_task(table_id,rowkey_hash,column_id,rowkey_predicate,request_id,"
          "definition_version,state,retry_count,eligible_ts,request_sql,max_retries) VALUES(" +
          std::to_string(table->get_table_id()) + "," + Info::quote_sql(s11_digest(predicate)) + "," +
          std::to_string(column.get_column_id()) + "," + Info::quote_sql(predicate) + "," +
          Info::quote_sql(request) + "," + std::to_string(column.get_schema_version()) + ",0,0,NOW(6)," +
          Info::quote_sql(payload) + "," + std::to_string(info.max_retries) + ")";
      if (OB_FAIL(s11_write(*connection, task)))
        break;
      continue;
    }
    // Clear all derived values before installing the physical new row, as native triggers do.
    op.clear_dml_evaluated_flag();
    for (auto &entry : new_values)
    {
      const auto *derived = table->get_column_schema(entry.first);
      // Vector index helper columns must be recalculated from the invalidated
      // result instead of restoring their values computed before this hook.
      if (derived && (derived->is_generated_column() || derived->is_vec_index_column()))
        continue;
      if (positions.count(entry.first))
      {
        auto *expr = ctdef.new_row_.at(positions[entry.first]);
        if (OB_FAIL(s11_set(*expr, eval, entry.second)))
          break;
      }
    }
    ObObj null_value;
    null_value.set_null();
    ObObj state;
    state.set_int(0);
    ObString req;
    if (OB_FAIL(ob_write_string(ctx.get_allocator(), s11_str(request), req)))
      break;
    ObObj req_value;
    req_value.set_varchar(req);
    std::string fingerprint = s11_digest(s11_text(column.get_ai_column_info()));
    ObString fp;
    if (OB_FAIL(ob_write_string(ctx.get_allocator(), s11_str(fingerprint), fp)))
      break;
    ObObj spec_value;
    spec_value.set_varchar(fp);
    ObObj updates[] = {null_value, state, req_value, spec_value};
    for (int i = 0; OB_SUCC(ret) && i < 4; ++i)
    {
      new_values[required[i]] = updates[i];
      ret = s11_set(*ctdef.new_row_.at(positions[required[i]]), eval, updates[i]);
    }
  }
  if (OB_FAIL(ret))
    LOG_WARN("AI column transaction hook failed", K(ret), K(event), K(table->get_table_id()));
  return ret;
}
int AiColumnDml::retry(ObExecContext &ctx, uint64_t table_id, const ObString &column_name,
                       const ObString &predicate)
{
  int ret = OB_SUCCESS;
  auto *session = ctx.get_my_session();
  if (!session)
    return OB_ERR_UNEXPECTED;
  ObSchemaGetterGuard guard;
  const ObTableSchema *table = nullptr;
  const ObDatabaseSchema *db = nullptr;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
    return ret;
  if (OB_FAIL(guard.get_table_schema(table_id, table)))
    return ret;
  if (!table)
    return OB_SCHEMA_EAGAIN;
  auto *column = table->get_column_schema(column_name);
  if (!column || !column->is_ai_column())
    return OB_NOT_SUPPORTED;
  if (OB_FAIL(guard.get_database_schema(table->get_database_id(), db)))
    return ret;
  if (!db)
    return OB_ERR_UNEXPECTED;
  std::string state = Info::quote_name(Info::hidden_name(column->get_column_id(), "state"));
  std::map<std::string, std::string> pseudo{
      {"status", "(CASE " + state + " WHEN 1 THEN 'READY' WHEN 2 THEN 'FAILED' ELSE 'PENDING' END)"}};
  std::string where = s11_bind(s11_text(predicate), pseudo, true);
  std::string sql = "UPDATE " + Info::quote_name(s11_text(db->get_database_name_str())) + "." +
                    Info::quote_name(s11_text(table->get_table_name_str())) + " SET " +
                    Info::quote_name(Info::hidden_name(column->get_column_id(), "request")) + "=UUID() " +
                    where;
  sqlclient::ObISQLConnectionGuard connection;
  if (OB_FAIL(ObInnerSQLConnection::create_spi_connection_with_external_session(session, connection)))
    return ret;
  AiColumnAccessGuard access(*session, 1);
  return s11_write(*connection, sql);
}

int AiColumnDml::check_strict(ObSQLSessionInfo &session, uint64_t table_id, uint64_t column_id)
{
  int ret = OB_SUCCESS;
  bool enabled = false;
  if (session.is_inner() || session.ai_column_access_mode() != 0)
    return ret;
  if (OB_FAIL(session.get_sys_variable(share::SYS_VAR_AI_COLUMN_STRICT_READ, enabled)))
    return ret;
  if (!enabled)
    return ret;
  ObSchemaGetterGuard guard;
  const ObTableSchema *table = nullptr;
  const ObDatabaseSchema *db = nullptr;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
    return ret;
  if (OB_FAIL(guard.get_table_schema(table_id, table)))
    return ret;
  if (!table)
    return OB_SCHEMA_EAGAIN;
  auto *col = table->get_column_schema(column_id);
  if (!col || !col->is_ai_column())
    return OB_SCHEMA_EAGAIN;
  if (OB_FAIL(guard.get_database_schema(table->get_database_id(), db)))
    return ret;
  if (!db)
    return OB_ERR_UNEXPECTED;
  sqlclient::ObISQLConnectionGuard connection;
  if (OB_FAIL(ObInnerSQLConnection::create_spi_connection_with_external_session(&session, connection)))
    return ret;
  AiColumnAccessGuard internal(session, 2);
  auto &conn = *connection;
  std::string state = Info::quote_name(Info::hidden_name(column_id, "state"));
  std::string sql = "SELECT 'incomplete' FROM " + Info::quote_name(s11_text(db->get_database_name_str())) +
                    "." + Info::quote_name(s11_text(table->get_table_name_str())) + " WHERE " + state +
                    " IS NULL OR " + state + "<>1 LIMIT 1";
  std::string value;
  ret = s11_read_scalar(conn, sql, value);
  if (ret == OB_ITER_END)
    ret = OB_SUCCESS;
  else if (OB_SUCC(ret))
  {
    ret = OB_ERR_AI_COLUMN_NOT_READY;
    LOG_USER_ERROR(OB_ERR_AI_COLUMN_NOT_READY, table_id, column_id);
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
