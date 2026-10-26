/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <cstdio>
#include <string>
#include <vector>
#include <sys/stat.h>
#include "lib/string/ob_string.h"
#include "common/object/ob_object.h"

struct _ParseNode;
namespace oceanbase { namespace sql {
class ObRawExpr;
class ObSQLSessionInfo;
class ObSelectStmt;

namespace file_sql {
// Bounds apply to individual records/pages, never to the size of a source file.
constexpr size_t MAX_RECORD = 16 * 1024 * 1024;
constexpr size_t MAX_COLUMNS = 4096;
enum class Type { NIL, BOOLEAN, BIGINT, DOUBLE, DATE, DATETIME, VARCHAR };
struct Column {
  std::string name;
  Type type = Type::NIL;
  bool nullable = false;
  int scale = 0;
};
struct Cell {
  std::string text;
  bool null = true;
  bool quoted = false;
};
struct Config {
  std::string format, path, nullstr;
  char delimiter = ',', quote = '"', escape = '"';
  bool header = true;
  std::vector<Column> columns;
  uint64_t device = 0, inode = 0;
  int64_t size = 0, mtime = 0, ctime = 0;
};

bool is_config(const common::ObString &text);
bool is_table(const ObRawExpr *expr);
int unpack(const common::ObString &text, Config &config);
int pack(const Config &config, common::ObIAllocator &allocator, common::ObString &text);
int check_enabled(ObSQLSessionInfo &session);
int secure_path(ObSQLSessionInfo &session, const std::string &path,
                bool output, std::string &canonical);
int bind(const _ParseNode &node, ObSQLSessionInfo &session, Config &config);
common::ObObjType obj_type(Type type);
const char *type_name(Type type);
int to_obj(const Cell &cell, Type type, common::ObObj &value);

class ParquetReader;
class Reader {
public:
  Reader() = default;
  ~Reader();
  int open(const Config &config, ObSQLSessionInfo &session,
           const std::vector<int64_t> &projection, bool inference = false);
  int next(std::vector<Cell> &row);
  int check_unchanged();
  void close();
  int64_t line() const { return record_line_; }
private:
  int csv(std::vector<Cell> &row);
  int json(std::vector<Cell> &row);
  Config config_;
  ObSQLSessionInfo *session_ = nullptr;
  FILE *file_ = nullptr;
  int64_t line_ = 1;
  int64_t record_line_ = 1;
  int64_t row_count_ = 0;
  bool inference_ = false;
  std::vector<std::string> glob_files_;
  size_t glob_pos_ = 0;
  ParquetReader *parquet_ = nullptr;
};

int infer(Config &config, ObSQLSessionInfo &session);
int make_copy_config(const _ParseNode &node, const ObSelectStmt &stmt,
                     ObSQLSessionInfo &session, common::ObIAllocator &allocator,
                     common::ObString &text);
class CopyWriter {
public:
  ~CopyWriter();
  int open(const common::ObString &text, ObSQLSessionInfo &session);
  int write(const std::vector<Cell> &row);
  int finish();
private:
  Config config_;
  ObSQLSessionInfo *session_ = nullptr;
  FILE *file_ = nullptr;
  int parent_fd_ = -1;
  std::string basename_, temporary_;
  bool published_ = false;
};
} // namespace file_sql
} } // namespace oceanbase::sql
