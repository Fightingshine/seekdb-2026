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

#pragma once

#include "lib/string/ob_sql_string.h"
#include "share/ob_thread_pool.h"
#include "share/schema/ob_table_schema.h"
#include "sql/parser/parse_node.h"
#include <string>
#include <vector>

namespace oceanbase
{
namespace sql
{
class ObExecContext;
class ObDMLBaseCtDef;
class ObTableModifyOp;
class ObSQLSessionInfo;

// Durable definition; column IDs rather than result nullness identify its state.
struct AiColumnInfo
{
  std::string expression;
  std::string system_prompt;
  std::vector<std::string> dependencies;
  int64_t max_retries = 2;
  uint64_t state_id = 0;
  uint64_t request_id = 0;
  uint64_t spec_id = 0;
  bool embedding = false;
  int load(common::ObIAllocator &allocator, const common::ObString &text);
  std::string encode() const;
  static std::string quote_json(const std::string &text);
  static std::string quote_sql(const std::string &text);
  static std::string quote_name(const std::string &text);
  static std::vector<std::string> arguments(const std::string &text);
  static std::string hidden_name(uint64_t column_id, const char *kind);
};

class AiColumnSchema
{
public:
  static int resolve(share::schema::ObColumnSchemaV2 &column, const ParseNode &node,
                     common::ObIAllocator &allocator);
  static int prepare_modify(share::schema::ObColumnSchemaV2 &column,
                            const share::schema::ObColumnSchemaV2 &origin,
                            const share::schema::ObTableSchema &table);
  static int finish(share::schema::ObTableSchema &table, uint64_t &last_id);
  static int add_hidden(share::schema::ObColumnSchemaV2 &column, share::schema::ObTableSchema &table,
                        uint64_t &last_id);
  static int validate(const share::schema::ObColumnSchemaV2 &column,
                      const share::schema::ObTableSchema &table);
  static bool has_ai_columns(const share::schema::ObTableSchema &table);
};

class AiColumnAccessGuard
{
public:
  AiColumnAccessGuard(ObSQLSessionInfo &session, int mode);
  ~AiColumnAccessGuard();

private:
  ObSQLSessionInfo &session_;
  int saved_;
};

class AiColumnDml
{
public:
  static int before_row(const ObDMLBaseCtDef &ctdef, ObTableModifyOp &op, int event,
                        bool after_write = false);
  static int retry(ObExecContext &ctx, uint64_t table_id, const common::ObString &column,
                   const common::ObString &predicate);
  static int check_strict(ObSQLSessionInfo &session, uint64_t table_id, uint64_t column_id);
};

class AiColumnWorker : public share::ObThreadPool
{
public:
  int start() override;
  void run1() override;

private:
  int process_one();
};
} // namespace sql
} // namespace oceanbase
