/* Copyright (c) 2025 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <atomic>
#include "lib/allocator/page_arena.h"
#include "data_plane/fts/ob_fts_parser_helper.h"

namespace oceanbase
{
namespace storage
{
// Contains validated values, never expression-frame or JSON-tree pointers.
struct TokenizeConfig
{
  ObFTParser parser_;
  ObFTParserProperty property_;
  int64_t output_mode_ = 0;
};

struct TokenizeConfigKey
{
  common::ObString parser_;
  common::ObString options_;
  uint64_t sql_mode_ = 0;
  int64_t arg_count_ = 0;
  common::ObCollationType collation_ = common::CS_TYPE_INVALID;
  common::ObCollationType parser_collation_ = common::CS_TYPE_INVALID;
  common::ObCollationType options_collation_ = common::CS_TYPE_INVALID;
  common::ObObjType parser_type_ = common::ObNullType;
  common::ObObjType options_type_ = common::ObNullType;
  bool parser_null_ = false;
  bool options_null_ = false;
  bool cacheable_ = true;
  bool same_parser(const TokenizeConfigKey &other) const;
  bool operator==(const TokenizeConfigKey &other) const;
};

// Caps retained parser/configuration pages. Exhaustion only disables reuse:
// the expression can replay the document using its ordinary temporary arena.
class TokenizeBudgetAllocator final : public common::ObIAllocator
{
public:
  static constexpr int64_t LIMIT = 256 * 1024;
  void *alloc(int64_t size) override;
  void *alloc(int64_t size, const common::ObMemAttr &) override { return alloc(size); }
  void free(void *ptr) override;
  int64_t total() const override { return bytes_; }
  int64_t used() const override { return bytes_; }
  bool exhausted() const { return exhausted_; }
  void clear_exhausted() { exhausted_ = false; }
private:
  struct alignas(16) Header { int64_t bytes_; };
  int64_t bytes_ = 0;
  bool exhausted_ = false;
};

// Session-owned memo of finished TOKENIZE results. A hit replays the exact bytes the miss path
// produced instead of re-deriving them. The key carries every input the result depends on plus
// the process-wide dictionary epoch, so rebuilding any dictionary forces a miss. Bounded by
// entry count, per-entry size and total bytes; over the cap the whole memo is dropped.
class TokenizeResultCache final
{
public:
  static constexpr int64_t ENTRY_COUNT = 8;
  static constexpr int64_t MAX_TEXT_BYTES = 4096;
  static constexpr int64_t MAX_VALUE_BYTES = 16 * 1024;
  static constexpr int64_t MAX_KEY_BYTES = 9 * 1024;
  static constexpr int64_t MAX_TOTAL_BYTES = 64 * 1024;
  bool find(const TokenizeConfigKey &key, int64_t output_mode, const common::ObString &text,
            int64_t epoch, common::ObString &value);
  int remember(const TokenizeConfigKey &key, int64_t output_mode, const common::ObString &text,
               int64_t epoch, const common::ObString &value);
  void reset();
  bool empty() const { return 0 == count_; }
private:
  static int64_t key_length(const TokenizeConfigKey &key, int64_t output_mode,
                            const common::ObString &text, int64_t epoch);
  static void write_key(const TokenizeConfigKey &key, int64_t output_mode,
                        const common::ObString &text, int64_t epoch, char *dst);
  struct Entry
  {
    char *key_ = nullptr;
    int64_t key_len_ = 0;
    common::ObString value_;
  };
  common::ObArenaAllocator arena_{lib::ObMemAttr("TokenizeResult")};
  // Reused while probing; the session lease makes single-threaded use safe.
  char key_scratch_[MAX_KEY_BYTES];
  Entry entries_[ENTRY_COUNT];
  int64_t next_entry_ = 0;
  int64_t count_ = 0;
  int64_t used_ = 0;
  bool disabled_ = false;
};

// Session-owned, non-serializable, and exclusively leased for an evaluation.
class TokenizeSessionState final
{
public:
  static constexpr int64_t ENTRY_COUNT = 8;
  static constexpr int64_t MAX_DOCUMENT_BYTES = 4096;
  static TokenizeSessionState *create();
  static void destroy(TokenizeSessionState *state);
  bool try_acquire();
  void release();
  const TokenizeConfig *find_parser(const TokenizeConfigKey &key) const;
  const TokenizeConfig *find(const TokenizeConfigKey &key) const;
  void remember(const TokenizeConfigKey &key, const TokenizeConfig &config);
  int prepare(const TokenizeConfig &config, common::ObIAllocator &output, int64_t text_length);
  bool exhausted() const { return allocator_.exhausted(); }
  void discard_workspace();
  ObFTParseHelper &helper() { return helper_; }
  ObFTWordMap &words() { return words_; }
  TokenizeResultCache &results() { return results_; }
private:
  TokenizeSessionState() = default;
  ~TokenizeSessionState();
  struct Entry
  {
    TokenizeConfigKey key_;
    TokenizeConfig config_;
    void *buffer_ = nullptr;
  };
  static int64_t reservation();
  TokenizeBudgetAllocator allocator_;
  Entry entries_[ENTRY_COUNT];
  int64_t next_entry_ = 0;
  std::atomic<bool> busy_{false};
  ObFTParseHelper helper_;
  ObFTWordMap words_;
  TokenizeResultCache results_;
};
} // namespace storage
} // namespace oceanbase
