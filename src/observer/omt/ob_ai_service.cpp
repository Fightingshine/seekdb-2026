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

#define USING_LOG_PREFIX SERVER_OMT
#include "ob_ai_service.h"
#include "observer/ai_service/ob_ai_service_executor.h"
#include "sql/privilege_check/ob_ai_model_priv_util.h"
#include "sql/session/ob_sql_session_info.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/engine/expr/ob_expr_uuid.h"
#include "observer/ob_inner_sql_connection.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "share/schema/ob_latest_schema_guard.h"
#include "share/schema/ob_table_schema.h"
#include "share/schema/ob_schema_utils.h"
#include "share/schema/ob_ai_column_schema.h"
#include "share/inner_table/ob_inner_table_schema_constants.h"
#include "rust/config.h"
#include "lib/string/ob_sql_string.h"
#include <algorithm>

using namespace oceanbase::share;
using namespace oceanbase::common;
namespace oceanbase
{
namespace omt
{

namespace
{

static const int64_t AI_WORKER_RECOVERY_SCAN_US = 60 * 1000 * 1000;
// Bound outstanding calls and intermediate values per worker.
static const int64_t AI_WORKER_BATCH_SIZE = 16;
static const int64_t AI_WORKER_LEASE_SECONDS = 300;
static const int64_t AI_WORKER_MIN_THREAD_COUNT = 1;
static const int64_t AI_WORKER_MAX_THREAD_COUNT = 64;
static const int64_t AI_WORKER_MAX_RESULT_HEX_BYTES = 32 * 1024 * 1024;
static const int64_t AI_WORKER_METADATA_QUERY_TIMEOUT_US = 1000 * 1000;

static const char *AI_TASK_TABLE_ID = "table_id";
static const char *AI_TASK_COLUMN_ID = "column_id";
static const char *AI_TASK_REQUEST_ID = "request_id";
static const char *AI_TASK_ROWKEY_PREDICATE = "rowkey_predicate";
static const char *AI_TASK_SPEC_VERSION = "spec_version";
static const char *AI_TASK_STATE = "state";
static const char *AI_TASK_RETRY_COUNT = "retry_count";
static const char *AI_TASK_ELIGIBLE_TS = "eligible_ts";
static const char *AI_TASK_LEASE_TOKEN = "lease_token";
static const char *AI_TASK_LAST_ERROR_CODE = "last_error_code";
static const char *AI_TASK_LAST_ERROR_MESSAGE = "last_error_message";
static const char *AI_TASK_GMT_MODIFIED = "gmt_modified";

struct ObAIWorkerTaskResult
{
  ObAIWorkerTaskResult()
      : column_id_(OB_INVALID_ID), stale_(false), schema_(NULL), retry_count_(0),
        eval_ret_(OB_SUCCESS), result_is_null_(false), result_hex_()
  {}
  uint64_t column_id_;
  bool stale_;
  const schema::ObAIColumnSchema *schema_;
  int64_t retry_count_;
  int eval_ret_;
  bool result_is_null_;
  ObString result_hex_;
  TO_STRING_KV(KP_(schema), K_(retry_count), K_(eval_ret),
               "result_hex_length", result_hex_.length());
};

struct AIWorkGroup
{
  ObString request_hex_;
  ObString rowkey_predicate_;
  ObSEArray<ObAIWorkerTaskResult, 4> tasks_;
  int64_t total_result_hex_bytes_ = 0;
};

int append_ai_identifier(ObSqlString &sql, const ObString &identifier)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier prefix", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < identifier.length(); ++i) {
    if ('`' == identifier.ptr()[i]) {
      if (OB_FAIL(sql.append("``"))) {
        LOG_WARN("failed to escape identifier", K(ret), K(identifier));
      }
    } else if (OB_FAIL(sql.append(identifier.ptr() + i, 1))) {
      LOG_WARN("failed to append identifier", K(ret), K(identifier));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier suffix", K(ret));
  }
  return ret;
}

int append_ai_qualified_table(ObSqlString &sql,
                              const ObString &database_name,
                              const ObString &table_name)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(append_ai_identifier(sql, database_name))) {
    LOG_WARN("failed to append database identifier", K(ret), K(database_name));
  } else if (OB_FAIL(sql.append("."))) {
    LOG_WARN("failed to append qualified table delimiter", K(ret));
  } else if (OB_FAIL(append_ai_identifier(sql, table_name))) {
    LOG_WARN("failed to append table identifier", K(ret), K(table_name));
  }
  return ret;
}

int append_ai_task_table(ObSqlString &sql)
{
  return append_ai_qualified_table(
      sql, ObString::make_string(OB_SYS_DATABASE_NAME),
      ObString::make_string(OB_ALL_AI_COLUMN_TASK_TNAME));
}

bool is_ai_hex_string(const ObString &value, const int64_t expected_len)
{
  bool valid = value.length() == expected_len;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

bool is_ai_hex_value(const ObString &value)
{
  bool valid = 0 == value.length() % 2;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

int generate_ai_lease_id(char (&lease_hex)[33])
{
  int ret = OB_SUCCESS;
  char uuid[sql::UuidCommon::LENGTH_UUID + 1] = {'\0'};
  int64_t pos = 0;
  if (OB_FAIL(sql::ObExprUuid::gen_server_uuid(
          uuid, sql::UuidCommon::LENGTH_UUID))) {
    LOG_WARN("failed to generate AI worker lease UUID", K(ret));
  } else {
    for (int64_t i = 0; i < sql::UuidCommon::LENGTH_UUID; ++i) {
      if ('-' != uuid[i]) {
        if (pos >= 32) {
          ret = OB_ERR_UNEXPECTED;
          break;
        }
        lease_hex[pos++] = uuid[i];
      }
    }
    if (OB_SUCC(ret) && 32 != pos) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI worker lease UUID has unexpected length", K(ret), K(pos));
    } else if (OB_SUCC(ret)) {
      lease_hex[pos] = '\0';
    }
  }
  return ret;
}

int append_ai_task_group_predicate(ObSqlString &sql,
                                   const uint64_t table_id,
                                   const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  if (!is_ai_hex_string(request_hex, 32)) {
    ret = OB_INVALID_ARGUMENT;
    LOG_WARN("invalid AI task request id", K(ret), K(request_hex));
  } else if (OB_FAIL(sql.append_fmt("`%s` = %lu AND `%s` = X'%.*s'",
                                    AI_TASK_TABLE_ID, table_id,
                                    AI_TASK_REQUEST_ID,
                                    request_hex.length(),
                                    request_hex.ptr()))) {
    LOG_WARN("failed to append AI task group predicate", K(ret));
  }
  return ret;
}

int finish_ai_worker_transaction(observer::ObInnerSQLConnection &conn,
                                 const int work_ret)
{
  int ret = work_ret;
  if (OB_SUCCESS == work_ret) {
    if (OB_FAIL(conn.commit())) {
      LOG_WARN("failed to commit AI worker transaction", K(ret));
    }
  } else {
    const int rollback_ret = conn.rollback();
    if (OB_SUCCESS != rollback_ret) {
      LOG_WARN("failed to rollback AI worker transaction", K(rollback_ret),
               K(work_ret));
    }
  }
  return ret;
}

int recover_ai_task_leases()
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  sqlclient::ObISQLConnectionGuard conn_guard;
  observer::ObInnerSQLConnection *conn = nullptr;
  int64_t affected_rows = 0;
  if (OB_FAIL(sql.append("UPDATE "))
      || OB_FAIL(append_ai_task_table(sql))
      || OB_FAIL(sql.append_fmt(" SET `%s` = %d, `%s` = NULL, `%s` = NOW(6) WHERE `%s` = %d",
                                AI_TASK_STATE, static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                                AI_TASK_LEASE_TOKEN, AI_TASK_ELIGIBLE_TS,
                                AI_TASK_STATE, static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
    LOG_WARN("failed to build startup AI lease recovery SQL", K(ret));
  } else if (OB_FAIL(observer::ObInnerSQLConnection::create_connection_with_owned_session(
                 false, 0, conn_guard))) {
    LOG_WARN("failed to create startup AI lease recovery connection", K(ret));
  } else if (OB_ISNULL(conn = static_cast<observer::ObInnerSQLConnection *>(conn_guard.get_ptr()))) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(conn->start_transaction())) {
    LOG_WARN("failed to start AI lease recovery transaction", K(ret));
  } else {
    conn->get_session().set_table_name_hidden(false);
    conn->get_session().set_ai_column_internal_dml(true);
    ret = finish_ai_worker_transaction(*conn, conn->execute_write(sql.string(), affected_rows));
    if (OB_SUCC(ret)) {
      LOG_INFO("recovered AI task leases at startup", K(affected_rows));
    } else {
      LOG_WARN("failed to recover AI task leases at startup", K(ret));
    }
  }
  return ret;
}

AIWorkGroup *find_group(const ObIArray<AIWorkGroup *> &groups, const ObString &request)
{
  AIWorkGroup *group = nullptr;
  for (int64_t i = 0; i < groups.count() && nullptr == group; ++i) {
    if (groups.at(i)->request_hex_ == request) {
      group = groups.at(i);
    }
  }
  return group;
}

int find_ai_task_candidates(observer::ObInnerSQLConnection &conn, ObIAllocator &allocator,
                            AIWorkGroup (&slots)[AI_WORKER_BATCH_SIZE],
                            ObIArray<AIWorkGroup *> &groups, uint64_t &table_id,
                            int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  ObISQLClient::ReadResult rows;
  sqlclient::ObMySQLResult *result = nullptr;
  conn.get_session().set_table_name_hidden(false);
  if (OB_FAIL(sql.append_fmt(
          "SELECT table_id, HEX(request_id) AS req, rowkey_predicate, "
          "TIMESTAMPDIFF(MICROSECOND, NOW(6), eligible_ts) AS wait_us FROM "))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE state IN (%d,%d,%d) ORDER BY eligible_ts LIMIT %ld",
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING), AI_WORKER_BATCH_SIZE))) {
  } else if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
  } else if (OB_ISNULL(result = rows.get_result())) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    int next_ret = OB_SUCCESS;
    while (OB_SUCC(ret) && OB_SUCCESS == (next_ret = result->next())) {
      int64_t id = 0;
      int64_t wait = 0;
      ObString request;
      ObString predicate;
      if (OB_FAIL(result->get_int("wait_us", wait))) {
      } else if (wait > 0) {
        next_wait_us = std::min(next_wait_us, wait);
        break;
      } else if (OB_FAIL(result->get_int("table_id", id))) {
      } else if (id <= 0) {
        ret = OB_ERR_UNEXPECTED;
      } else if (!groups.empty() && table_id != static_cast<uint64_t>(id)) {
        // A batch shares one table schema guard and one database context.
      } else if (OB_FAIL(result->get_varchar("req", request))) {
      } else if (OB_ISNULL(find_group(groups, request))) {
        if (groups.count() >= AI_WORKER_BATCH_SIZE || !is_ai_hex_string(request, 32)) {
          ret = OB_ERR_UNEXPECTED;
        } else {
          AIWorkGroup &group = slots[groups.count()];
          table_id = static_cast<uint64_t>(id);
          if (OB_FAIL(result->get_varchar("rowkey_predicate", predicate))) {
          } else if (OB_FAIL(ob_write_string(allocator, request, group.request_hex_))) {
          } else if (OB_FAIL(ob_write_string(allocator, predicate, group.rowkey_predicate_))) {
          } else if (OB_FAIL(groups.push_back(&group))) {
          }
        }
      }
    }
    if (OB_SUCC(ret) && next_ret != OB_SUCCESS && next_ret != OB_ITER_END) {
      ret = next_ret;
    }
  }
  return ret;
}

int append_ai_batch_predicate(ObSqlString &sql, uint64_t table_id,
                              const ObIArray<AIWorkGroup *> &groups)
{
  int ret = OB_SUCCESS;
  if (groups.empty()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(sql.append_fmt("table_id = %lu AND request_id IN (", table_id))) {
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
    const ObString &request = groups.at(i)->request_hex_;
    if (OB_FAIL(sql.append_fmt("%sX'%.*s'", i == 0 ? "" : ",", request.length(), request.ptr()))) {
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(sql.append(")"))) {
  }
  return ret;
}

int claim_ai_task_groups(observer::ObInnerSQLConnection &conn, const uint64_t table_id,
                         const ObIArray<AIWorkGroup *> &groups, const char *lease_hex,
                         bool &claimed)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  int64_t affected_rows = 0;
  if (OB_FAIL(sql.append("UPDATE "))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(" SET state = %d, lease_token = X'%s', "
                  "eligible_ts = DATE_ADD(NOW(6), INTERVAL %ld SECOND), gmt_modified = NOW(6) WHERE ",
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING), lease_hex,
                  AI_WORKER_LEASE_SECONDS))) {
  } else if (OB_FAIL(append_ai_batch_predicate(sql, table_id, groups))) {
  } else if (OB_FAIL(sql.append_fmt(" AND eligible_ts <= NOW(6) AND state IN (%d,%d,%d)",
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                  static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
  } else if (OB_FAIL(conn.start_transaction())) {
  } else {
    ret = finish_ai_worker_transaction(conn, conn.execute_write(sql.string(), affected_rows));
    claimed = OB_SUCC(ret) && affected_rows > 0;
  }
  return ret;
}

int fetch_claimed_ai_tasks(observer::ObInnerSQLConnection &conn,
                           const schema::ObTableSchema &base_schema, const uint64_t table_id,
                           ObIArray<AIWorkGroup *> &groups, const char *lease_hex)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  ObISQLClient::ReadResult rows;
  sqlclient::ObMySQLResult *result = nullptr;
  if (OB_FAIL(sql.append("SELECT HEX(request_id) AS req, column_id, spec_version, retry_count FROM "))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append(" WHERE "))) {
  } else if (OB_FAIL(append_ai_batch_predicate(sql, table_id, groups))) {
  } else if (OB_FAIL(sql.append_fmt(" AND lease_token = X'%s' AND state = %d ORDER BY request_id, column_id",
                 lease_hex, static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
  } else if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
  } else if (OB_ISNULL(result = rows.get_result())) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    int next_ret = OB_SUCCESS;
    while (OB_SUCC(ret) && OB_SUCCESS == (next_ret = result->next())) {
      ObAIWorkerTaskResult task;
      ObString request;
      AIWorkGroup *group = nullptr;
      int64_t version = 0;
      int64_t column_id = 0;
      if (OB_FAIL(result->get_varchar("req", request))) {
      } else if (OB_ISNULL(group = find_group(groups, request))) {
        ret = OB_ERR_UNEXPECTED;
      } else if (OB_FAIL(result->get_int("column_id", column_id))) {
      } else if (OB_FAIL(result->get_int("spec_version", version))) {
      } else if (OB_FAIL(result->get_int("retry_count", task.retry_count_))) {
      } else if (column_id <= 0 || version < 0 || group->tasks_.count() >= OB_MAX_COLUMN_NUMBER) {
        ret = OB_ERR_UNEXPECTED;
      } else {
        task.column_id_ = static_cast<uint64_t>(column_id);
        task.schema_ = base_schema.get_ai_column_schema(task.column_id_);
        task.stale_ = OB_ISNULL(task.schema_) || task.schema_->get_spec_version() != version;
        if (OB_FAIL(group->tasks_.push_back(task))) {
        }
      }
    }
    if (OB_SUCC(ret) && next_ret != OB_ITER_END) {
      ret = next_ret;
    }
  }
  return ret;
}

int append_ai_writeback_guard(ObSqlString &sql, const schema::ObTableSchema &base_schema,
                              const schema::ObAIColumnSchema &ai_schema, const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  const auto *request_column = base_schema.get_column_schema(ai_schema.get_request_column_id());
  const auto *spec_column = base_schema.get_column_schema(ai_schema.get_result_spec_column_id());
  const auto *state_column = base_schema.get_column_schema(ai_schema.get_state_column_id());
  if (OB_ISNULL(request_column) || OB_ISNULL(spec_column)
      || OB_ISNULL(state_column)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("AI writeback guard metadata is missing", K(ret), K(ai_schema.get_column_id()));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, request_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback request guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = X'%.*s' AND ", request_hex.length(),
                 request_hex.ptr()))) {
    LOG_WARN("failed to append AI writeback request id", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, spec_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback spec guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %ld AND ", ai_schema.get_spec_version()))) {
    LOG_WARN("failed to append AI writeback spec version", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, state_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback state guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %d",
                 static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    LOG_WARN("failed to append AI writeback pending state", K(ret));
  }
  return ret;
}

struct AIColumnInput
{
  AIWorkGroup *group_;
  ObAIWorkerTaskResult *task_;
  bool received_;
};

int read_ai_result(sqlclient::ObMySQLResult &result, ObIAllocator &allocator, AIColumnInput &input)
{
  int ret = OB_SUCCESS;
  ObString hex;
  ObAIWorkerTaskResult &task = *input.task_;
  int64_t &total = input.group_->total_result_hex_bytes_;
  if (OB_FAIL(result.get_varchar("__ai_result", hex))) {
    if (OB_ERR_NULL_VALUE == ret) {
      task.result_is_null_ = true;
      ret = OB_SUCCESS;
    }
  } else if (!is_ai_hex_value(hex)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (hex.length() > AI_WORKER_MAX_RESULT_HEX_BYTES - total) {
    ret = OB_SIZE_OVERFLOW;
    LOG_WARN("AI row result exceeds bounded worker memory", K(ret), K(hex.length()), K(total));
  } else if (OB_FAIL(ob_write_string(allocator, hex, task.result_hex_))) {
  } else {
    total += hex.length();
  }
  return ret;
}

// Evaluate one stored column expression for several row requests. Use the
// guarded request ID to correlate results even when the scan reorders rows.
int evaluate_ai_column(observer::ObInnerSQLConnection &conn,
                       ObIAllocator &allocator,
                       const schema::ObDatabaseSchema &database_schema,
                       const schema::ObTableSchema &base_schema,
                       ObIArray<AIColumnInput> &inputs,
                       int64_t begin, int64_t end)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  const schema::ObAIColumnSchema &spec = *inputs.at(begin).task_->schema_;
  const auto *request_col = base_schema.get_column_schema(spec.get_request_column_id());
  const ObString &expr = spec.get_normalized_expr();
  if (OB_ISNULL(request_col) || expr.empty()) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(sql.append("SELECT HEX("))
             || OB_FAIL(append_ai_identifier(sql, request_col->get_column_name_str()))
             || OB_FAIL(sql.append_fmt(") AS __ai_request, HEX((%.*s)) AS __ai_result FROM ",
                                       expr.length(), expr.ptr()))
             || OB_FAIL(append_ai_qualified_table(sql, database_schema.get_database_name_str(),
                                                  base_schema.get_table_name_str()))
             || OB_FAIL(sql.append(" WHERE "))) {
  }
  for (int64_t i = begin; OB_SUCC(ret) && i < end; ++i) {
    const AIWorkGroup &group = *inputs.at(i).group_;
    if (OB_FAIL(sql.append_fmt("%s(%.*s AND ", i == begin ? "" : " OR ",
                               group.rowkey_predicate_.length(), group.rowkey_predicate_.ptr()))
        || OB_FAIL(append_ai_writeback_guard(sql, base_schema, spec, group.request_hex_))
        || OB_FAIL(sql.append(")"))) {
    }
  }
  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = nullptr;
    conn.get_session().set_table_name_hidden(false);
    conn.get_session().set_sql_mode(spec.get_sql_mode());
    if (!spec.get_time_zone().empty()
        && OB_FAIL(conn.set_session_variable(ObString::make_string("time_zone"), spec.get_time_zone()))) {
    } else if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      while (OB_SUCC(ret) && OB_SUCCESS == (ret = result->next())) {
        ObString request;
        if (OB_FAIL(result->get_varchar("__ai_request", request))) {
        } else {
          int64_t i = begin;
          while (i < end && inputs.at(i).group_->request_hex_ != request) {
            ++i;
          }
          if (i >= end || inputs.at(i).received_) {
            ret = OB_ERR_UNEXPECTED;
          } else {
            AIColumnInput &input = inputs.at(i);
            input.task_->eval_ret_ = read_ai_result(*result, allocator, input);
            input.received_ = true;
          }
        }
      }
      if (ret == OB_ITER_END) {
        ret = OB_SUCCESS;
        for (int64_t i = begin; i < end; ++i) {
          inputs.at(i).task_->stale_ = !inputs.at(i).received_;
        }
      }
    }
  }
  return ret;
}

int evaluate_ai_groups(observer::ObInnerSQLConnection &conn,
                       ObIAllocator &allocator,
                       const schema::ObDatabaseSchema &database_schema,
                       const schema::ObTableSchema &base_schema,
                       ObIArray<AIWorkGroup *> &groups)
{
  int ret = OB_SUCCESS;
  for (int64_t col = 0; OB_SUCC(ret) && col < base_schema.get_ai_column_schema_count(); ++col) {
    const schema::ObAIColumnSchema *spec = base_schema.get_ai_column_schema_by_idx(col);
    ObSEArray<AIColumnInput, 16> inputs;
    for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
      AIWorkGroup &group = *groups.at(i);
      for (int64_t j = 0; OB_SUCC(ret) && j < group.tasks_.count(); ++j) {
        ObAIWorkerTaskResult &task = group.tasks_.at(j);
        if (!task.stale_ && task.schema_ == spec) {
          ret = inputs.push_back(AIColumnInput{&group, &task, false});
        }
      }
    }
    if (OB_SUCC(ret) && !inputs.empty()) {
      const int batch_ret = evaluate_ai_column(conn, allocator, database_schema, base_schema,
                                                inputs, 0, inputs.count());
      if (batch_ret != OB_SUCCESS) {
        // A rejected provider input can fail a whole SQL batch. Retry only
        // unfinished rows so independent requests can commit their results.
        for (int64_t i = 0; i < inputs.count(); ++i) {
          AIColumnInput &input = inputs.at(i);
          if (!input.received_) {
            const int row_ret = inputs.count() == 1 ? batch_ret :
                evaluate_ai_column(conn, allocator, database_schema, base_schema, inputs, i, i + 1);
            if (row_ret != OB_SUCCESS) {
              input.task_->eval_ret_ = row_ret;
            }
          }
        }
      }
    }
  }
  return ret;
}

int change_ai_task_group_state(observer::ObInnerSQLConnection &conn,
                               const uint64_t table_id,
                               const ObString &request_hex,
                               const char *lease_hex,
                               const int error_code,
                               const int64_t retry_count,
                               const bool remove_tasks)
{
  int ret = OB_SUCCESS;
  int work_ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  if (remove_tasks) {
    if (OB_FAIL(sql.append("DELETE FROM "))) {
      LOG_WARN("failed to start stale AI task delete", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized stale AI task table", K(ret));
    } else if (OB_FAIL(sql.append(" WHERE "))) {
      LOG_WARN("failed to append stale AI task WHERE", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append stale AI task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append stale AI task lease", K(ret));
    }
  } else {
    const int64_t shift = std::min<int64_t>(retry_count, 6);
    const int64_t delay_seconds = std::min<int64_t>(1LL << shift, 60);
    if (OB_FAIL(sql.append("UPDATE "))) {
      LOG_WARN("failed to start AI task retry", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized AI retry task table", K(ret));
    } else if (OB_FAIL(sql.append_fmt(
                   " SET `%s` = %d, `%s` = `%s` + 1,"
                   " `%s` = DATE_ADD(NOW(6), INTERVAL %ld SECOND),"
                   " `%s` = NULL, `%s` = %d,"
                   " `%s` = 'AI expression evaluation failed',"
                   " `%s` = NOW(6) WHERE ",
                   AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                   AI_TASK_RETRY_COUNT, AI_TASK_RETRY_COUNT,
                   AI_TASK_ELIGIBLE_TS, delay_seconds,
                   AI_TASK_LEASE_TOKEN, AI_TASK_LAST_ERROR_CODE, error_code,
                   AI_TASK_LAST_ERROR_MESSAGE, AI_TASK_GMT_MODIFIED))) {
      LOG_WARN("failed to append AI task retry values", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append AI retry task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append AI retry task lease", K(ret));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI task state transaction", K(ret),
             K(remove_tasks));
  } else if (OB_SUCC(ret)) {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to change AI task group state", K(ret), K(sql),
               K(remove_tasks));
    }
    work_ret = ret;
    ret = finish_ai_worker_transaction(conn, work_ret);
  }
  return ret;
}

// Lock the base row and select only derivations that still belong to this
// request. This keeps a single UPDATE for triggers, constraints and indexes.
int select_current_ai_tasks(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            ObIArray<const ObAIWorkerTaskResult *> &current)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  OZ(sql.append("SELECT "));
  for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
    OZ(sql.append(i > 0 ? ", IFNULL(" : "IFNULL("));
    OZ(append_ai_writeback_guard(sql, base_schema, *current.at(i)->schema_, request_hex));
    OZ(sql.append(", 0)"));
  }
  if (OB_FAIL(ret)) {
  } else if (OB_FAIL(sql.append(" FROM "))) {
  } else if (OB_FAIL(append_ai_qualified_table(sql, database_schema.get_database_name_str(),
                                               base_schema.get_table_name_str()))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE %.*s FOR UPDATE", rowkey_predicate.length(), rowkey_predicate.ptr()))) {
  } else {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(result->next())) {
      if (OB_ITER_END == ret) {
        current.reset();
        ret = OB_SUCCESS;
      }
    } else {
      int64_t kept = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
        int64_t matches = 0;
        if (OB_FAIL(result->get_int(i, matches))) {
        } else if (matches != 0) {
          current.at(kept++) = current.at(i);
        }
      }
      while (current.count() > kept) {
        current.pop_back();
      }
    }
  }
  return ret;
}

int update_ai_results(observer::ObInnerSQLConnection &conn,
                      const schema::ObDatabaseSchema &database_schema,
                      const schema::ObTableSchema &base_schema,
                      const ObString &rowkey_predicate,
                      const ObIArray<const ObAIWorkerTaskResult *> &tasks)
{
  int ret = OB_SUCCESS;
  int64_t base_affected_rows = 0;
  ObSqlString update_sql;
  if (tasks.empty()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(update_sql.append("UPDATE "))) {
    LOG_WARN("failed to start AI writeback SQL", K(ret));
  } else if (OB_FAIL(append_ai_qualified_table(
                 update_sql, database_schema.get_database_name_str(),
                 base_schema.get_table_name_str()))) {
    LOG_WARN("failed to append AI writeback base table", K(ret));
  } else if (OB_FAIL(update_sql.append(" SET "))) {
    LOG_WARN("failed to append AI writeback SET", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = *tasks.at(i);
    const schema::ObColumnSchemaV2 *result_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_column_id());
    const schema::ObColumnSchemaV2 *state_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_state_column_id());
    if (OB_ISNULL(result_column) || OB_ISNULL(state_column)) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI writeback column metadata is missing", K(ret), K(i));
    } else if (i > 0 && OB_FAIL(update_sql.append(", "))) {
      LOG_WARN("failed to append AI writeback delimiter", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, result_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI result column", K(ret));
    } else if (OB_SUCCESS == task.eval_ret_ && !task.result_is_null_
               && OB_FAIL(update_sql.append_fmt(
                      " = CONVERT(X'%.*s' USING utf8mb4), ",
                      task.result_hex_.length(), task.result_hex_.ptr()))) {
      LOG_WARN("failed to append AI result value", K(ret));
    } else if ((OB_SUCCESS != task.eval_ret_ || task.result_is_null_)
               && OB_FAIL(update_sql.append(" = NULL, "))) {
      LOG_WARN("failed to append terminal AI null result", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, state_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI value state column", K(ret));
    } else {
      const schema::ObAIColumnValueState value_state =
          OB_SUCCESS == task.eval_ret_ ? schema::AI_COLUMN_VALUE_STATE_READY
                                       : schema::AI_COLUMN_VALUE_STATE_FAILED;
      if (OB_FAIL(update_sql.append_fmt(
              " = %d", static_cast<int>(value_state)))) {
        LOG_WARN("failed to append AI value state", K(ret));
      }
    }
  }
  if (OB_SUCC(ret)
      && OB_FAIL(update_sql.append_fmt(" WHERE %.*s",
                                      rowkey_predicate.length(),
                                      rowkey_predicate.ptr()))) {
    LOG_WARN("failed to append AI writeback rowkey", K(ret));
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.execute_write(update_sql.string(), base_affected_rows))) {
    LOG_WARN("failed to publish AI results", K(ret), K(update_sql));
  } else if (OB_SUCC(ret) && base_affected_rows != 1) {
    ret = OB_EAGAIN;
  }
  return ret;
}

// Lock the persisted definition in the writeback transaction. A concurrent
// redefinition updates this same row, so its commit orders publication.
int lock_ai_definition(observer::ObInnerSQLConnection &conn,
                       const schema::ObAIColumnSchema &definition, bool &current)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  ObISQLClient::ReadResult rows;
  sqlclient::ObMySQLResult *result = nullptr;
  int64_t version = 0;
  current = false;
  if (OB_FAIL(sql.assign_fmt("SELECT spec_version FROM oceanbase.%s WHERE table_id = %lu"
                             " AND column_id = %lu FOR UPDATE", OB_ALL_AI_COLUMN_TNAME,
                             schema::ObSchemaUtils::get_extract_schema_id(definition.get_table_id()),
                             definition.get_column_id()))) {
  } else if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
  } else if (OB_ISNULL(result = rows.get_result())) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(result->next())) {
    if (OB_ITER_END == ret) {
      ret = OB_SUCCESS;
    }
  } else if (OB_FAIL(result->get_int("spec_version", version))) {
  } else {
    current = version == definition.get_spec_version();
  }
  return ret;
}

struct AILeaseKey
{
  ObString request_hex_;
  uint64_t column_id_;
};

struct AILeaseCleanup
{
  ObSEArray<AILeaseKey, AI_WORKER_BATCH_SIZE> published_;
  ObSEArray<AILeaseKey, AI_WORKER_BATCH_SIZE> stale_;
};

// Check all published leases in the same transaction as the base-row updates.
// Each tuple identifies one distinct primary key, so a missing lease cannot
// be masked by deleting a different task. Stale keys may already be absent.
int delete_ai_leases(observer::ObInnerSQLConnection &conn, const uint64_t table_id,
                     const char *lease_hex, const ObIArray<AILeaseKey> &keys,
                     const bool require_all)
{
  int ret = OB_SUCCESS;
  for (int64_t begin = 0; OB_SUCC(ret) && begin < keys.count();) {
    const int64_t end = std::min(begin + 2 * AI_WORKER_BATCH_SIZE, keys.count());
    ObSqlString sql;
    int64_t deleted = 0;
    OZ(sql.append("DELETE FROM "));
    OZ(append_ai_task_table(sql));
    OZ(sql.append_fmt(" WHERE table_id = %lu AND lease_token = X'%s' AND (request_id, column_id) IN (",
                      table_id, lease_hex));
    for (int64_t i = begin; OB_SUCC(ret) && i < end; ++i) {
      const AILeaseKey &key = keys.at(i);
      OZ(sql.append_fmt("%s(X'%.*s',%lu)", i == begin ? "" : ",",
                        key.request_hex_.length(), key.request_hex_.ptr(), key.column_id_));
    }
    OZ(sql.append(")"));
    OZ(conn.execute_write(sql.string(), deleted));
    if (OB_SUCC(ret) && require_all && deleted != end - begin) {
      ret = OB_EAGAIN;
    }
    begin = end;
  }
  return ret;
}

int finish_ai_writeback(observer::ObInnerSQLConnection &conn, const uint64_t table_id,
                        const char *lease_hex, const AILeaseCleanup &cleanup, int ret)
{
  OZ(delete_ai_leases(conn, table_id, lease_hex, cleanup.published_, true));
  OZ(delete_ai_leases(conn, table_id, lease_hex, cleanup.stale_, false));
  return finish_ai_worker_transaction(conn, ret);
}

int write_ai_task_group(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const uint64_t table_id,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            AILeaseCleanup &cleanup,
                            const ObIArray<ObAIWorkerTaskResult> &tasks,
                            const ObIArray<const schema::ObAIColumnSchema *> *locked_defs = nullptr)
{
  int ret = OB_SUCCESS;
  ObSEArray<const ObAIWorkerTaskResult *, 4> current;
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = tasks.at(i);
    bool active = false;
    if (task.stale_) {
      continue;
    } else if (nullptr != locked_defs) {
      for (int64_t j = 0; !active && j < locked_defs->count(); ++j) {
        active = locked_defs->at(j) == task.schema_;
      }
    } else if (OB_FAIL(lock_ai_definition(conn, *task.schema_, active))) {
      LOG_WARN("failed to lock AI definition", K(ret), K(task.column_id_));
    }
    if (OB_SUCC(ret) && active && OB_FAIL(current.push_back(&task))) {
    }
  }
  conn.get_session().set_table_name_hidden(false);
  if (OB_SUCC(ret) && !current.empty()
      && OB_FAIL(select_current_ai_tasks(conn, database_schema, base_schema, rowkey_predicate,
                                         request_hex, current))) {
    LOG_WARN("failed to verify AI request on the base row", K(ret), K(table_id));
  } else if (OB_SUCC(ret) && !current.empty()
             && OB_FAIL(update_ai_results(conn, database_schema, base_schema, rowkey_predicate, current))) {
  }
  int64_t published_idx = 0;
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = tasks.at(i);
    const bool published = published_idx < current.count() && current.at(published_idx) == &task;
    AILeaseKey key{request_hex, task.column_id_};
    if (published) {
      OZ(cleanup.published_.push_back(key));
      ++published_idx;
    } else {
      OZ(cleanup.stale_.push_back(key));
    }
  }
  return ret;
}

int writeback_ai_task_group(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const uint64_t table_id,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            const char *lease_hex,
                            const ObIArray<ObAIWorkerTaskResult> &tasks)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI writeback transaction", K(ret));
  } else {
    AILeaseCleanup cleanup;
    ret = write_ai_task_group(conn, database_schema, base_schema, table_id, rowkey_predicate,
                              request_hex, cleanup, tasks);
    ret = finish_ai_writeback(conn, table_id, lease_hex, cleanup, ret);
  }
  return ret;
}

int publish_ai_group(observer::ObInnerSQLConnection &conn,
                     const schema::ObDatabaseSchema &database_schema,
                     const schema::ObTableSchema &base_schema, const uint64_t table_id,
                     const char *lease_hex, AIWorkGroup &group)
{
  int ret = OB_SUCCESS;
  const ObString &request_hex = group.request_hex_;
  const ObString &rowkey_predicate = group.rowkey_predicate_;
  ObIArray<ObAIWorkerTaskResult> &tasks = group.tasks_;
  bool need_retry = false;
  int first_error = OB_SUCCESS;
  int64_t max_retry_count = 0;
  for (int64_t i = 0; i < tasks.count(); ++i) {
    max_retry_count = std::max(max_retry_count, tasks.at(i).retry_count_);
    if (OB_SUCCESS != tasks.at(i).eval_ret_) {
      if (OB_SUCCESS == first_error) {
        first_error = tasks.at(i).eval_ret_;
      }
      if (tasks.at(i).retry_count_
          < tasks.at(i).schema_->get_max_retries()) {
        need_retry = true;
      }
    }
  }
  if (need_retry) {
    if (OB_FAIL(change_ai_task_group_state(
            conn, table_id, request_hex, lease_hex,
            first_error, max_retry_count, false))) {
      LOG_WARN("failed to reschedule AI task group", K(ret));
    }
  } else {
    const int writeback_ret = writeback_ai_task_group(
        conn, database_schema, base_schema, table_id,
        rowkey_predicate, request_hex, lease_hex, tasks);
    if (OB_SUCCESS == writeback_ret) {
      // Complete: all affected AI values became visible in one transaction.
    } else if (OB_EAGAIN == writeback_ret) {
      LOG_INFO("AI task group lease changed during writeback",
               K(writeback_ret), K(table_id));
    } else {
      bool retry_writeback = false;
      for (int64_t i = 0; i < tasks.count(); ++i) {
        retry_writeback = retry_writeback || (!tasks.at(i).stale_
            && tasks.at(i).retry_count_ < tasks.at(i).schema_->get_max_retries());
      }
      if (retry_writeback) {
        if (OB_FAIL(change_ai_task_group_state(
                conn, table_id, request_hex, lease_hex,
                writeback_ret, max_retry_count, false))) {
          LOG_WARN("failed to reschedule AI writeback", K(ret),
                   K(writeback_ret));
        }
      } else {
        for (int64_t i = 0; i < tasks.count(); ++i) {
          tasks.at(i).eval_ret_ = writeback_ret;
          tasks.at(i).result_hex_.reset();
        }
        if (OB_FAIL(writeback_ai_task_group(
                conn, database_schema, base_schema, table_id,
                rowkey_predicate, request_hex,
                lease_hex, tasks))) {
          LOG_WARN("failed to persist terminal AI writeback failure",
                   K(ret), K(writeback_ret));
        }
      }
    }
  }
  return ret;
}

// Short publication transactions acquire definition locks in column-id order,
// then base rows in canonical key-predicate order. Model calls have completed
// before any of these locks are taken.
int try_publish_ai_batch(observer::ObInnerSQLConnection &conn,
                         const schema::ObDatabaseSchema &database_schema,
                         const schema::ObTableSchema &base_schema, const uint64_t table_id,
                         const char *lease_hex, const ObIArray<AIWorkGroup *> &groups,
                         bool &published)
{
  int ret = OB_SUCCESS;
  published = false;
  AIWorkGroup *sorted_groups[AI_WORKER_BATCH_SIZE];
  ObSEArray<const schema::ObAIColumnSchema *, AI_WORKER_BATCH_SIZE> definitions;
  int64_t task_count = 0;
  int64_t bytes = 0;
  bool eligible = groups.count() > 1 && groups.count() <= AI_WORKER_BATCH_SIZE;
  for (int64_t i = 0; OB_SUCC(ret) && eligible && i < groups.count(); ++i) {
    AIWorkGroup &group = *groups.at(i);
    sorted_groups[i] = &group;
    bytes += group.total_result_hex_bytes_;
    task_count += group.tasks_.count();
    // Claiming a row also claims siblings beyond the initial candidate limit.
    // Keep unusually wide rows on the single-row path to bound lock duration.
    eligible = bytes <= AI_WORKER_MAX_RESULT_HEX_BYTES && task_count <= 2 * AI_WORKER_BATCH_SIZE;
    for (int64_t j = 0; OB_SUCC(ret) && eligible && j < group.tasks_.count(); ++j) {
      const auto &task = group.tasks_.at(j);
      if (task.eval_ret_ != OB_SUCCESS) {
        eligible = false;
      } else if (!task.stale_ && !has_exist_in_array(definitions, task.schema_)) {
        ret = definitions.push_back(task.schema_);
      }
    }
  }
  if (OB_SUCC(ret) && eligible) {
    std::sort(sorted_groups, sorted_groups + groups.count(), [](const AIWorkGroup *a, const AIWorkGroup *b) {
      const int cmp = a->rowkey_predicate_.compare(b->rowkey_predicate_);
      return cmp < 0 || (cmp == 0 && a->request_hex_.compare(b->request_hex_) < 0);
    });
    if (definitions.count() > 1) {
      std::sort(&definitions.at(0), &definitions.at(0) + definitions.count(),
                [](const schema::ObAIColumnSchema *a, const schema::ObAIColumnSchema *b) {
                  return a->get_column_id() < b->get_column_id();
                });
    }
    if (OB_FAIL(conn.start_transaction())) {
      LOG_WARN("failed to start batched AI writeback", K(ret), K(table_id));
    } else {
      AILeaseCleanup cleanup;
      int64_t kept = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < definitions.count(); ++i) {
        bool current = false;
        if (OB_FAIL(lock_ai_definition(conn, *definitions.at(i), current))) {
        } else if (current) {
          definitions.at(kept++) = definitions.at(i);
        }
      }
      while (definitions.count() > kept) {
        definitions.pop_back();
      }
      for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
        const AIWorkGroup &group = *sorted_groups[i];
        if (!group.tasks_.empty()) {
          ret = write_ai_task_group(conn, database_schema, base_schema, table_id, group.rowkey_predicate_,
                                    group.request_hex_, cleanup, group.tasks_, &definitions);
        }
      }
      ret = finish_ai_writeback(conn, table_id, lease_hex, cleanup, ret);
      published = OB_SUCC(ret);
    }
    // Once the transaction is over, recheck each group independently on a
    // conflict. Its request/version/lease guards also cover an uncertain commit.
    if (OB_FAIL(ret) && !conn.is_in_trans()) {
      ret = OB_SUCCESS;
    }
  }
  return ret;
}

int process_ai_batch(observer::ObInnerSQLConnection &conn, ObIAllocator &allocator,
                     uint64_t table_id, const char *lease_hex, ObIArray<AIWorkGroup *> &groups)
{
  int ret = OB_SUCCESS;
  schema::ObSchemaGetterGuard schema_guard;
  const schema::ObTableSchema *base_schema = nullptr;
  const schema::ObDatabaseSchema *database_schema = nullptr;
  bool stale = false;
  if (OB_ISNULL(GCTX.schema_service_)) {
    ret = OB_NOT_INIT;
  } else if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard_with_version_in_inner_table(schema_guard))) {
  } else if (OB_FAIL(schema_guard.get_table_schema(table_id, base_schema))) {
  } else if (OB_ISNULL(base_schema) || !base_schema->is_user_table() || base_schema->is_index_table()
             || base_schema->get_ai_column_schema_count() == 0) {
    stale = true;
  } else if (OB_FAIL(schema_guard.get_database_schema(base_schema->get_database_id(), database_schema))) {
  } else if (OB_ISNULL(database_schema)) {
    stale = true;
  } else if (conn.get_session().get_database_name() != database_schema->get_database_name_str()
             && OB_FAIL(conn.get_session().set_default_database(database_schema->get_database_name_str()))) {
  } else if (OB_FAIL(fetch_claimed_ai_tasks(conn, *base_schema, table_id, groups, lease_hex))) {
  } else if (OB_FAIL(evaluate_ai_groups(conn, allocator, *database_schema, *base_schema, groups))) {
  }
  bool published = false;
  if (OB_SUCC(ret) && !stale) {
    ret = try_publish_ai_batch(conn, *database_schema, *base_schema, table_id, lease_hex, groups, published);
  }
  for (int64_t i = 0; !published && OB_SUCC(ret) && i < groups.count(); ++i) {
    AIWorkGroup &group = *groups.at(i);
    if (stale) {
      ret = change_ai_task_group_state(conn, table_id, group.request_hex_, lease_hex, OB_SCHEMA_ERROR, 0, true);
    } else if (!group.tasks_.empty()) {
      ret = publish_ai_group(conn, *database_schema, *base_schema, table_id, lease_hex, group);
    }
  }
  return ret;
}

} // namespace

ObAiService::ObAiService()
  : share::ObThreadPool(),
    is_inited_(false),
    worker_cond_(),
    picker_active_(false),
    next_probe_ts_(0),
    startup_recovery_done_(false)
{
}

ObAiService::~ObAiService()
{
  destroy();
}

int ObAiService::server_module_init(ObAiService* &ai_service)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(ai_service)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ai_service->init())) {
  }
  return ret;
}

int ObAiService::init()
{
  int ret = OB_SUCCESS;
  const int64_t worker_thread_count = config::ai_column_worker_thread_count();
  if (IS_INIT) {
    ret = OB_INIT_TWICE;
    LOG_WARN("ObAiService already initialized", K(ret));
  } else if (OB_UNLIKELY(worker_thread_count < AI_WORKER_MIN_THREAD_COUNT
                         || worker_thread_count > AI_WORKER_MAX_THREAD_COUNT)) {
    ret = OB_INVALID_CONFIG;
    LOG_WARN("invalid AI column worker thread count",
             K(ret), K(worker_thread_count));
  } else if (FALSE_IT(ObThreadPool::set_run_wrapper(
                 share::server_runtime()))) {
  } else if (OB_FAIL(ObThreadPool::set_thread_count(worker_thread_count))) {
    LOG_WARN("failed to configure AI worker thread count",
             K(ret), K(worker_thread_count));
  } else if (OB_FAIL(worker_cond_.init(ObWaitEventIds::DEFAULT_COND_WAIT))) {
    LOG_WARN("failed to initialize AI worker condition", K(ret));
  } else if (OB_FAIL(ObThreadPool::init())) {
    LOG_WARN("failed to initialize AI worker thread", K(ret));
    worker_cond_.destroy();
  } else {
    is_inited_ = true;
    LOG_INFO("AI service initialized", K(worker_thread_count));
  }
  return ret;
}

int ObAiService::start()
{
  int ret = OB_SUCCESS;
  if (!is_inited_) {
    ret = OB_NOT_INIT;
    LOG_WARN("AI service is not initialized", K(ret));
  } else if (OB_FAIL(ObThreadPool::start())) {
    LOG_WARN("failed to start AI worker", K(ret));
  }
  return ret;
}

void ObAiService::stop()
{
  ObThreadPool::stop();
  ObThreadCondGuard guard(worker_cond_);
  worker_cond_.broadcast();
}

void ObAiService::wait()
{
  ObThreadPool::wait();
}

void ObAiService::destroy()
{
  if (is_inited_) {
    stop();
    wait();
    worker_cond_.destroy();
    is_inited_ = false;
  }
}

void ObAiService::run1()
{
  // A single local writer owns this store. Before this pool issues its first
  // claim, every RUNNING lease belongs to an earlier process. A standby must
  // wait for promotion to finish before doing the same recovery.
  if (get_thread_idx() == 0) {
    while (!has_set_stop()) {
      if (share::server_is_write_enabled() && OB_SUCCESS == recover_ai_task_leases()) {
        ObThreadCondGuard guard(worker_cond_);
        startup_recovery_done_ = true;
        worker_cond_.broadcast();
        break;
      }
      ObThreadCondGuard guard(worker_cond_);
      if (!has_set_stop()) {
        worker_cond_.wait_us(1000 * 1000);
      }
    }
  } else {
    ObThreadCondGuard guard(worker_cond_);
    while (!startup_recovery_done_ && !has_set_stop()) {
      worker_cond_.wait_us(1000 * 1000);
    }
  }
  sqlclient::ObISQLConnectionGuard conn_guard;
  while (acquire_picker_()) {
    int ret = OB_SUCCESS;
    bool claimed = false;
    uint64_t table_id = OB_INVALID_ID;
    int64_t wait_us = AI_WORKER_RECOVERY_SCAN_US;
    char lease_hex[33] = {};
    AIWorkGroup slots[AI_WORKER_BATCH_SIZE];
    ObSEArray<AIWorkGroup *, AI_WORKER_BATCH_SIZE> groups;
    ObArenaAllocator allocator("AIColumnWorker");
    observer::ObInnerSQLConnection *conn = nullptr;
    if (conn_guard.get_ptr() == nullptr
        && OB_FAIL(observer::ObInnerSQLConnection::create_connection_with_owned_session(false, 0, conn_guard))) {
    } else if (OB_ISNULL(conn = static_cast<observer::ObInnerSQLConnection *>(conn_guard.get_ptr()))) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      conn->get_session().set_ai_column_internal_dml(true);
      conn->set_user_timeout(AI_WORKER_METADATA_QUERY_TIMEOUT_US);
      ret = find_ai_task_candidates(*conn, allocator, slots, groups, table_id, wait_us);
      conn->set_user_timeout(0);
      if (OB_SUCC(ret) && !groups.empty()) {
        if (OB_FAIL(generate_ai_lease_id(lease_hex))) {
        } else if (OB_FAIL(claim_ai_task_groups(*conn, table_id, groups, lease_hex, claimed))) {
        }
      }
    }
    // Pass the picker to another worker before doing HTTP or writeback.
    release_picker_(OB_SUCCESS != ret ? AI_WORKER_METADATA_QUERY_TIMEOUT_US : (groups.empty() ? wait_us : 0));
    if (OB_SUCC(ret) && claimed) {
      ret = process_ai_batch(*conn, allocator, table_id, lease_hex, groups);
      // Writeback may have set a retry deadline earlier than the old lease.
      wakeup();
    }
    if (OB_FAIL(ret)) {
      LOG_WARN("AI worker batch failed", K(ret), K(table_id), K(groups.count()), K(claimed));
      conn_guard.reset();
    }
  }
}

void ObAiService::wakeup()
{
  ObThreadCondGuard guard(worker_cond_);
  next_probe_ts_ = 0;
  worker_cond_.signal();
}

bool ObAiService::acquire_picker_()
{
  ObThreadCondGuard guard(worker_cond_);
  bool acquired = false;
  while (!acquired && !has_set_stop()) {
    const int64_t wait_us = next_probe_ts_ - ObTimeUtility::current_monotonic_time();
    if (!picker_active_ && wait_us <= 0) {
      picker_active_ = true;
      acquired = true;
      // A commit during the probe clears this deadline and triggers a new probe.
      next_probe_ts_ = INT64_MAX;
    } else {
      worker_cond_.wait_us(picker_active_ ? AI_WORKER_RECOVERY_SCAN_US : wait_us);
    }
  }
  return acquired;
}

void ObAiService::release_picker_(const int64_t wait_us)
{
  ObThreadCondGuard guard(worker_cond_);
  picker_active_ = false;
  next_probe_ts_ = std::min(next_probe_ts_, ObTimeUtility::current_monotonic_time() + wait_us);
  worker_cond_.signal();
}

int ObAiService::get_ai_service_guard(ObAiServiceGuard &ai_service_guard)
{
  // TODO: implement after cache support
  int ret = OB_SUCCESS;
  return ret;
}

ObAiServiceGuard::ObAiServiceGuard()
  : local_allocator_(ObMemAttr("AiServiceGuard", ObCtxIds::DEFAULT_CTX_ID))
{
}

ObAiServiceGuard::~ObAiServiceGuard()
{
}

int ObAiServiceGuard::check_access_privilege()
{
  int ret = OB_SUCCESS;
  bool has_priv = false;

  sql::ObSQLSessionInfo *session = nullptr;
  if (OB_ISNULL(session = THIS_WORKER.get_session())) {
    // system background task thread do not have session, skip check
  } else {
    ObArenaAllocator tmp_allocator;
    share::schema::ObSchemaGetterGuard *schema_guard = session->get_cur_exec_ctx()->get_sql_ctx()->schema_guard_;
    if (OB_ISNULL(schema_guard)) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      sql::ObAIServiceEndpointPrivUtil priv_util(*schema_guard);
      share::schema::ObSessionPrivInfo session_priv;
      uint64_t user_id = session->get_priv_user_id();
      if (user_id == OB_INVALID_ID) {
        user_id = OB_SYS_USER_ID;
      }
      if (OB_FAIL(schema_guard->get_session_priv_info(
                                                    user_id,
                                                    session->get_database_name(),
                                                    session_priv))) {
      } else if (OB_FAIL(priv_util.check_access_ai_model_priv(tmp_allocator, session_priv, has_priv))) {
      } else if (!has_priv) {
        ret = OB_ERR_NO_PRIVILEGE;
        LOG_WARN("no privilege for ai model access", K(ret));
        LOG_USER_ERROR(OB_ERR_NO_PRIVILEGE, "access ai model");
      }
    }
  }

  return ret;
}

int ObAiServiceGuard::get_ai_endpoint(const common::ObString &name, const share::ObAiModelEndpointInfo *&endpoint_info)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (OB_FAIL(check_access_privilege())) {
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint(local_allocator_, name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

int ObAiServiceGuard::get_ai_endpoint_by_ai_model_name(const common::ObString &ai_model_name, const share::ObAiModelEndpointInfo *&endpoint_info, bool need_check)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (need_check && OB_FAIL(check_access_privilege())) {
    LOG_WARN("failed to check access privilege", K(ret));
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint_by_ai_model_name(local_allocator_, ai_model_name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

} // namespace omt
} // namespace oceanbase
