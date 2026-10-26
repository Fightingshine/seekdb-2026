/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once
#include "sql/engine/basic/file_sql.h"

namespace oceanbase { namespace sql { namespace file_sql {
int parquet_schema(FILE *file, Config &config);
class ParquetReader {
public:
  ParquetReader();
  ~ParquetReader();
  int open(FILE *file, const Config &config, const std::vector<int64_t> &projection);
  int next(std::vector<Cell> &row);
private:
  struct Impl;
  Impl *impl_;
};
} } }
