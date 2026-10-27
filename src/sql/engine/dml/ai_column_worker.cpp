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
#include "common/mysqlclient/ob_mysql_proxy.h"
#include "common/mysqlclient/ob_mysql_transaction.h"
#include "lib/worker.h"
#include "observer/omt/ob_ai_service.h"
#include "share/ob_server_struct.h"
#include "sql/engine/dml/ai_column.h"
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_client.h"
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <thread>

namespace oceanbase
{
using namespace common;
using namespace share;
using namespace share::schema;
namespace sql
{
namespace
{
using Info = AiColumnInfo;
std::string ac_text(const ObString &s)
{
  return std::string(s.ptr() ? s.ptr() : "", s.length());
}
ObString ac_str(const std::string &s)
{
  return ObString(s.size(), s.data());
}
struct AiTask
{
  int64_t table_id = 0, column_id = 0, version = 0, state = 0, retries = 0, max_retries = 0;
  std::string hash, predicate, request, owner, payload, result;
  std::string where() const
  {
    return "table_id=" + std::to_string(table_id) + " AND rowkey_hash=" + Info::quote_sql(hash) +
           " AND column_id=" + std::to_string(column_id) + " AND request_id=" + Info::quote_sql(request);
  }
  std::string group() const
  {
    return "table_id=" + std::to_string(table_id) + " AND rowkey_hash=" + Info::quote_sql(hash) +
           " AND request_id=" + Info::quote_sql(request);
  }
};
int ac_tasks(ObISQLClient &client, const std::string &where, std::vector<AiTask> &tasks)
{
  int ret = OB_SUCCESS;
  ObMySQLProxy::MySQLResult result;
  std::string sql =
      "SELECT "
      "table_id,column_id,definition_version,state,retry_count,max_retries,rowkey_hash,rowkey_predicate,"
      "request_id,owner,request_sql,result_value FROM oceanbase.__all_ai_column_task " +
      where;
  if (OB_FAIL(client.read(result, sql.c_str())))
  {
  }
  else if (!result.get_result())
    ret = OB_ERR_UNEXPECTED;
  else
    while (OB_SUCC(ret) && OB_SUCC(result.get_result()->next()))
    {
      auto &row = *result.get_result();
      AiTask task;
      int64_t *ints[] = {&task.table_id, &task.column_id, &task.version,
                         &task.state,    &task.retries,   &task.max_retries};
      for (int i = 0; OB_SUCC(ret) && i < 6; ++i)
        ret = row.get_int(i, *ints[i]);
      std::string *strings[] = {&task.hash,  &task.predicate, &task.request,
                                &task.owner, &task.payload,   &task.result};
      for (int i = 0; OB_SUCC(ret) && i < 6; ++i)
      {
        ObString value;
        int rc = row.get_varchar(i + 6, value);
        if (rc != OB_ERR_NULL_VALUE && rc != OB_SUCCESS)
          ret = rc;
        else
          *strings[i] = ac_text(value);
      }
      if (OB_SUCC(ret))
        tasks.push_back(std::move(task));
    }
  return ret == OB_ITER_END ? OB_SUCCESS : ret;
}
const std::string &ac_boot()
{
  static const std::string boot = std::to_string(ObTimeUtility::current_time()) + "-";
  return boot;
}
int ac_write(ObISQLClient &client, const std::string &sql, int64_t *count = nullptr)
{
  int64_t affected = 0;
  int ret = client.write(sql.c_str(), affected);
  if (count)
    *count = affected;
  return ret;
}
int ac_table(const AiTask &task, ObSchemaGetterGuard &guard, const ObTableSchema *&table)
{
  int ret = OB_SUCCESS;
  if (!GCTX.schema_service_)
    ret = OB_ERR_UNEXPECTED;
  else if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
  {
  }
  else
    ret = guard.get_table_schema(task.table_id, table);
  return ret;
}
int ac_call(const AiTask &task, const ObColumnSchemaV2 &column, std::string &value)
{
  int ret = OB_SUCCESS;
  ObArenaAllocator allocator("AiColumnCall");
  ObJsonNode *node = nullptr;
  if (OB_FAIL(ObJsonParser::get_tree(&allocator, task.payload.data(), task.payload.size(), node)))
    return ret;
  if (!node || node->json_type() != ObJsonNodeType::J_OBJECT)
    return OB_INVALID_DATA;
  auto &request = *static_cast<ObJsonObject *>(node);
  auto *model_node = request.get_value("model"), *input_node = request.get_value("prompt"),
       *config_node = request.get_value("config"), *system_node = request.get_value("system");
  if (!model_node || model_node->json_type() != ObJsonNodeType::J_STRING || !input_node || !system_node ||
      system_node->json_type() != ObJsonNodeType::J_STRING)
    return OB_INVALID_ARGUMENT;
  // SQL NULL inputs propagate without making an external request.
  if (input_node->json_type() == ObJsonNodeType::J_NULL)
  {
    value = "NULL";
    return column.is_collection() ? OB_SUCCESS : OB_INVALID_ARGUMENT;
  }
  ObString model_name(model_node->get_data_length(), model_node->get_data());
  ObString input, system(system_node->get_data_length(), system_node->get_data());
  if (input_node->json_type() == ObJsonNodeType::J_STRING)
    input.assign_ptr(const_cast<char *>(input_node->get_data()), input_node->get_data_length());
  else if (input_node->json_type() == ObJsonNodeType::J_OBJECT)
  {
    if (OB_FAIL(ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(
            allocator, static_cast<ObJsonObject *>(input_node), input)))
      return ret;
  }
  else
    return OB_INVALID_ARGUMENT;
  if (input.empty())
    return OB_INVALID_ARGUMENT;
  ObJsonObject *config = nullptr;
  if (config_node && config_node->json_type() != ObJsonNodeType::J_NULL)
  {
    if (config_node->json_type() == ObJsonNodeType::J_STRING)
    {
      ObJsonNode *decoded = nullptr;
      if (OB_FAIL(ObJsonParser::get_tree(&allocator, config_node->get_data(), config_node->get_data_length(),
                                         decoded)))
        return ret;
      config_node = decoded;
    }
    if (!config_node || config_node->json_type() != ObJsonNodeType::J_OBJECT)
      return OB_INVALID_ARGUMENT;
    config = static_cast<ObJsonObject *>(config_node);
  }
  ObSchemaGetterGuard guard;
  ObAIFuncExprInfo *model_info = nullptr;
  omt::ObAiServiceGuard endpoint_guard;
  const ObAiModelEndpointInfo *endpoint = nullptr;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(guard)))
  {
  }
  else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_name, guard, model_info)))
  {
  }
  else if (OB_FAIL(endpoint_guard.get_ai_endpoint_by_ai_model_name(model_name, endpoint, false)))
  {
  }
  if (OB_FAIL(ret) || !endpoint || !model_info)
    return OB_SUCC(ret) ? OB_ERR_UNEXPECTED : ret;
  AiColumnInfo info;
  if (OB_FAIL(info.load(allocator, column.get_ai_column_info())))
    return ret;
  ObString access_key, request_model = endpoint->get_request_model_name();
  if (request_model.empty())
    request_model = model_info->model_;
  ObArray<ObString> headers;
  ObJsonObject *body = nullptr, *response = nullptr;
  ObIJsonBase *output = nullptr;
  ObAIFuncClient client;
  client.set_timeout_sec(5);
  client.set_max_retry_times(0);
  if (OB_FAIL(endpoint->get_unencrypted_access_key(allocator, access_key)))
    return ret;
  if (info.embedding)
  {
    if (!config && OB_FAIL(ObAIFuncJsonUtils::get_json_object(allocator, config)))
      return ret;
    std::string type = ac_text(column.get_extended_type_info().at(0));
    size_t begin = type.find('(');
    int64_t dimension =
        std::strtoll(type.c_str() + (begin == std::string::npos ? 0 : begin + 1), nullptr, 10);
    auto *dim = config->get_value("dimensions");
    if (dim && (dim->json_type() != ObJsonNodeType::J_INT || dim->get_int() != dimension))
      return OB_ERR_INVALID_VECTOR_DIM;
    if (!dim)
    {
      ObJsonInt *number = nullptr;
      if (OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, dimension, number)))
        return ret;
      if (OB_FAIL(config->add(ObString("dimensions"), number)))
        return ret;
    }
    ObAIFuncIEmbed *provider = nullptr;
    ObArray<ObString> inputs;
    if (OB_FAIL(ObAIFuncUtils::get_embed_provider(allocator, endpoint->get_provider(), provider)))
    {
    }
    else if (OB_FAIL(provider->get_header(allocator, access_key, headers)))
    {
    }
    else if (OB_FAIL(inputs.push_back(input)))
    {
    }
    else if (OB_FAIL(provider->get_body(allocator, request_model, inputs, config, body)))
    {
    }
    else if (OB_FAIL(client.send_post(allocator, endpoint->get_url(), headers, body, response)))
    {
    }
    else if (OB_FAIL(provider->parse_output(allocator, response, output)))
    {
    }
    else if (!output || output->json_type() != ObJsonNodeType::J_ARRAY || output->element_count() != 1)
      ret = OB_INVALID_DATA;
    else
      output = static_cast<ObJsonArray *>(output)->get_value(0);
  }
  else
  {
    ObAIFuncIComplete *provider = nullptr;
    if (OB_FAIL(ObAIFuncUtils::get_complete_provider(allocator, endpoint->get_provider(), provider)))
    {
    }
    else if (OB_FAIL(provider->get_header(allocator, access_key, headers)))
    {
    }
    else if (OB_FAIL(provider->get_body(allocator, request_model, system, input, config, body)))
    {
    }
    else if (config && config->get_value("system_prompt") && OB_FAIL(body->remove(ObString("system_prompt"))))
    {
    }
    else if (OB_FAIL(client.send_post(allocator, endpoint->get_url(), headers, body, response)))
    {
    }
    else
      ret = provider->parse_output(allocator, response, output);
  }
  if (OB_FAIL(ret))
    return ret;
  ObString raw;
  if (info.embedding)
  {
    std::string type = ac_text(column.get_extended_type_info().at(0));
    size_t begin = type.find('(');
    int64_t dim = std::strtoll(type.c_str() + (begin == std::string::npos ? 0 : begin + 1), nullptr, 10);
    if (!output || output->json_type() != ObJsonNodeType::J_ARRAY ||
        static_cast<int64_t>(output->element_count()) != dim)
      return OB_ERR_INVALID_VECTOR_DIM;
    for (uint64_t i = 0; i < output->element_count(); ++i)
    {
      auto *element = static_cast<ObJsonArray *>(output)->get_value(i);
      if (!element || !element->is_number() ||
          (element->json_type() == ObJsonNodeType::J_DOUBLE && !std::isfinite(element->get_double())))
        return OB_INVALID_DATA;
    }
    if (OB_FAIL(ObAIFuncJsonUtils::print_json_to_str(allocator, output, raw)))
      return ret;
    value = ac_text(raw); // Native vector literal; VECTOR(n) is not a CAST target.
  }
  else
  {
    if (!output || output->json_type() != ObJsonNodeType::J_STRING)
      return OB_INVALID_DATA;
    raw.assign_ptr(const_cast<char *>(output->get_data()), output->get_data_length());
    std::string str = ac_text(raw);
    if (column.is_json())
    {
      ObJsonNode *json = nullptr;
      if (OB_FAIL(ObJsonParser::get_tree(&allocator, raw.ptr(), raw.length(), json)))
        return ret;
      value = "CAST(" + Info::quote_sql(str) + " AS JSON)";
    }
    else if (ob_is_integer_type(column.get_data_type()))
    {
      const char *first = str.data(), *last = first + str.size();
      while (first != last && std::isspace(static_cast<unsigned char>(*first)))
        ++first;
      while (last != first && std::isspace(static_cast<unsigned char>(last[-1])))
        --last;
      const auto type = column.get_data_type();
      if (ob_is_unsigned_type(type))
      {
        uint64_t parsed = 0;
        auto rc = std::from_chars(first, last, parsed);
        const int bits = type == ObUTinyIntType
                             ? 8
                             : (type == ObUSmallIntType
                                    ? 16
                                    : (type == ObUMediumIntType ? 24 : (type == ObUInt32Type ? 32 : 64)));
        if (rc.ec != std::errc() || rc.ptr != last || first == last ||
            (bits < 64 && parsed > ((uint64_t(1) << bits) - 1)))
          return OB_INVALID_DATA;
        value = std::to_string(parsed);
      }
      else
      {
        int64_t parsed = 0;
        auto rc = std::from_chars(first, last, parsed);
        const int bits =
            type == ObTinyIntType
                ? 8
                : (type == ObSmallIntType ? 16
                                          : (type == ObMediumIntType ? 24 : (type == ObInt32Type ? 32 : 64)));
        if (rc.ec != std::errc() || rc.ptr != last || first == last ||
            (bits < 64 &&
             (parsed < -(int64_t(1) << (bits - 1)) || parsed > ((int64_t(1) << (bits - 1)) - 1))))
          return OB_INVALID_DATA;
        value = std::to_string(parsed);
      }
    }
    else if (ob_is_numeric_type(column.get_data_type()))
    {
      if (str.find_first_of("xXpP") != std::string::npos)
        return OB_INVALID_DATA;
      errno = 0;
      char *end = nullptr;
      double parsed = std::strtod(str.c_str(), &end);
      if (end == str.c_str() || errno == ERANGE || !std::isfinite(parsed))
        return OB_INVALID_DATA;
      while (end && std::isspace(static_cast<unsigned char>(*end)))
        ++end;
      if (!end || *end)
        return OB_INVALID_DATA;
      if (ob_is_unsigned_type(column.get_data_type()) && parsed < 0)
        return OB_INVALID_DATA;
      if (ob_is_float_type(column.get_data_type()) && std::abs(parsed) > std::numeric_limits<float>::max())
        return OB_INVALID_DATA;
      value = Info::quote_sql(str);
    }
    else
    {
      if (column.get_data_type() == ObVarcharType || column.get_data_type() == ObCharType)
      {
        const int64_t characters = column.get_collation_type() == CS_TYPE_BINARY
                                       ? str.size()
                                       : ObCharset::strlen_char(CS_TYPE_UTF8MB4_BIN, str.data(), str.size());
        if (characters > column.get_data_length())
          return OB_ERR_DATA_TOO_LONG;
      }
      value = Info::quote_sql(str);
    }
  }
  return ret;
}
int ac_publish(const AiTask &task)
{
  int ret = OB_SUCCESS;
  ObMySQLTransaction trans;
  std::vector<AiTask> group;
  if (OB_FAIL(trans.start(GCTX.sql_proxy_)))
    return ret;
  if (OB_FAIL(ac_tasks(trans, "WHERE " + task.group() + " ORDER BY column_id FOR UPDATE", group)))
  {
  }
  else
  {
    bool terminal = !group.empty();
    for (auto &item : group)
      if (item.state != 2 && item.state != 4)
        terminal = false;
    if (terminal)
    {
      ObSchemaGetterGuard guard;
      const ObTableSchema *table = nullptr;
      ret = ac_table(task, guard, table);
      if (ret == OB_TABLE_NOT_EXIST)
        ret = OB_SUCCESS;
      if (OB_SUCC(ret) && table)
      {
        const ObDatabaseSchema *database = nullptr;
        if (OB_FAIL(guard.get_database_schema(table->get_database_id(), database)))
        {
        }
        else if (!database)
          ret = OB_ERR_UNEXPECTED;
        else
        {
          ObArenaAllocator allocator;
          std::string set, conditions;
          for (auto &item : group)
          {
            auto *column = table->get_column_schema(item.column_id);
            if (!column || !column->is_ai_column() || column->get_schema_version() != item.version)
              continue;
            AiColumnInfo info;
            if (OB_FAIL(info.load(allocator, column->get_ai_column_info())))
              break;
            if (!set.empty())
              set += ",";
            set += Info::quote_name(ac_text(column->get_column_name_str())) + "=" +
                   (item.state == 2 ? item.result : "NULL") + "," +
                   Info::quote_name(Info::hidden_name(column->get_column_id(), "state")) + "=" +
                   (item.state == 2 ? "1" : "2");
            conditions += " AND " + Info::quote_name(Info::hidden_name(column->get_column_id(), "request")) +
                          "=" + Info::quote_sql(item.request);
          }
          if (OB_SUCC(ret) && !set.empty())
          {
            std::string sql = "UPDATE " + Info::quote_name(ac_text(database->get_database_name_str())) + "." +
                              Info::quote_name(ac_text(table->get_table_name_str())) + " SET " + set +
                              " WHERE " + task.predicate + conditions;
            ret = ac_write(trans, sql);
          }
        }
      }
      if (OB_SUCC(ret))
        ret = ac_write(trans, "DELETE FROM oceanbase.__all_ai_column_task WHERE " + task.group());
    }
  }
  int end_ret = trans.end(OB_SUCC(ret));
  if (OB_SUCC(ret))
    ret = end_ret;
  if (OB_FAIL(ret))
  {
    // A publication error must not starve unrelated rows behind this group.
    const int publication_ret = ret;
    (void)ac_write(*GCTX.sql_proxy_, "UPDATE oceanbase.__all_ai_column_task SET "
                                     "eligible_ts=DATE_ADD(NOW(6),INTERVAL 1 SECOND),last_error=" +
                                         std::to_string(publication_ret) + " WHERE " + task.group() +
                                         " AND state IN (2,4)");
  }
  return ret;
}
} // namespace
int AiColumnWorker::start()
{
  int ret = set_thread_count(2);
  if (OB_SUCC(ret))
    ret = share::ObThreadPool::start();
  return ret;
}
void AiColumnWorker::run1()
{
  lib::set_thread_name("AiColumn");
  while (!has_set_stop())
  {
    THIS_WORKER.set_timeout_ts(ObTimeUtility::current_time() + 15 * 1000000L);
    int ret = process_one();
    if (ret != OB_SUCCESS && ret != OB_ITER_END && ret != OB_TABLE_NOT_EXIST && ret != OB_SCHEMA_EAGAIN)
    {
      if (REACH_TIME_INTERVAL(5000000))
        LOG_WARN("AI column worker iteration failed", K(ret));
    }
    if (ret != OB_SUCCESS)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}
int AiColumnWorker::process_one()
{
  int ret = OB_SUCCESS;
  if (!GCTX.sql_proxy_ || !GCTX.schema_service_ || !GCTX.schema_service_->is_runtime_schema_refreshed())
    return OB_SCHEMA_EAGAIN;
  std::vector<AiTask> tasks;
  const std::string expired =
      "(lease_until<NOW(6) OR owner NOT LIKE " + Info::quote_sql(ac_boot() + "%") + ")";
  const std::string eligible =
      "WHERE ((state IN (0,3) AND eligible_ts<=NOW(6)) OR (state=1 AND " + expired +
      ") OR (state IN (2,4) AND eligible_ts<=NOW(6) AND NOT EXISTS (SELECT 1 FROM "
      "oceanbase.__all_ai_column_task other WHERE other.table_id=__all_ai_column_task.table_id AND "
      "other.rowkey_hash=__all_ai_column_task.rowkey_hash AND "
      "other.request_id=__all_ai_column_task.request_id AND other.state NOT IN (2,4)))) ORDER BY "
      "eligible_ts,table_id,column_id LIMIT 1";
  if (OB_FAIL(ac_tasks(*GCTX.sql_proxy_, eligible, tasks)))
    return ret;
  if (tasks.empty())
    return OB_ITER_END;
  auto &task = tasks[0];
  if (task.state == 2 || task.state == 4)
    return ac_publish(task);
  static std::atomic<uint64_t> serial{0};
  std::string owner = ac_boot() + std::to_string(++serial);
  int64_t affected = 0;
  std::string claim = "UPDATE oceanbase.__all_ai_column_task SET state=1,owner=" + Info::quote_sql(owner) +
                      ",lease_until=DATE_ADD(NOW(6),INTERVAL 30 SECOND) WHERE " + task.where() +
                      " AND ((state IN (0,3) AND eligible_ts<=NOW(6)) OR (state=1 AND " + expired + "))";
  if (OB_FAIL(ac_write(*GCTX.sql_proxy_, claim, &affected)))
    return ret;
  if (affected != 1)
    return OB_ITER_END;
  ObSchemaGetterGuard guard;
  const ObTableSchema *table = nullptr;
  ret = ac_table(task, guard, table);
  if (ret == OB_TABLE_NOT_EXIST)
  {
    return ac_write(*GCTX.sql_proxy_, "DELETE FROM oceanbase.__all_ai_column_task WHERE " + task.where() +
                                          " AND owner=" + Info::quote_sql(owner));
  }
  if (OB_FAIL(ret))
    return ret;
  auto *column = table ? table->get_column_schema(task.column_id) : nullptr;
  if (!column || !column->is_ai_column() || column->get_schema_version() != task.version)
  {
    return ac_write(*GCTX.sql_proxy_, "DELETE FROM oceanbase.__all_ai_column_task WHERE " + task.where() +
                                          " AND owner=" + Info::quote_sql(owner));
  }
  std::string value;
  int call_ret = ac_call(task, *column, value);
  bool retry = call_ret != OB_SUCCESS && task.retries < task.max_retries;
  std::string update = "UPDATE oceanbase.__all_ai_column_task SET state=" +
                       std::to_string(retry ? 3 : (call_ret == OB_SUCCESS ? 2 : 4)) +
                       ",last_error=" + std::to_string(call_ret) +
                       ",result_value=" + (call_ret == OB_SUCCESS ? Info::quote_sql(value) : "NULL") +
                       ",lease_until=NULL,owner=NULL";
  if (retry)
    update += ",retry_count=retry_count+1,eligible_ts=DATE_ADD(NOW(6),INTERVAL 1 SECOND)";
  update += " WHERE " + task.where() + " AND state=1 AND owner=" + Info::quote_sql(owner);
  if (OB_FAIL(ac_write(*GCTX.sql_proxy_, update, &affected)))
    return ret;
  if (affected == 1 && !retry)
    ret = ac_publish(task);
  return ret;
}
} // namespace sql
} // namespace oceanbase
