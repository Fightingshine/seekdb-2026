/* Copyright (c) 2025 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>
#include "data_plane/fts/ob_tokenize_runtime.h"
#include "storage/fts/dict/ob_ft_dict_hub.h"
#include "storage/fts/dict/ob_ft_cache.h"
#include "storage/fts/dict/ob_ft_dict.h"
#include "share/cache/ob_kv_storecache.h"
using namespace oceanbase;
using namespace oceanbase::common;
using namespace oceanbase::storage;
int main()
{
  TokenizeBudgetAllocator budget;
  void *block = budget.alloc(64);
  assert(block && reinterpret_cast<uintptr_t>(block) % 16 == 0);
  assert(!budget.alloc(TokenizeBudgetAllocator::LIMIT));
  assert(budget.exhausted());
  budget.free(block);
  assert(budget.total() == 0);
  budget.clear_exhausted();

  TokenizeConfig config;
  assert(config.parser_.init(ObString("beng")) == OB_SUCCESS);
  ObFTParserJsonProps props;
  assert(props.init() == OB_SUCCESS);
  assert(props.rebuild_props_for_ddl(ObString("beng.1"), CS_TYPE_UTF8MB4_BIN, false) == OB_SUCCESS);
  assert(config.property_.parse_for_parser_helper(config.parser_, props, false) == OB_SUCCESS);
  ObArenaAllocator output("RuntimeUnit");
  ObString json;
  assert(props.to_format_json(output, json) == OB_SUCCESS);
  ObFTParserProperty roundtrip;
  assert(roundtrip.parse_for_parser_helper(config.parser_, json) == OB_SUCCESS);
  assert(roundtrip.is_equal(config.property_));
  assert(ObFTParseData::init_global() == OB_SUCCESS);
  ObObjMeta meta; meta.set_varchar(); meta.set_collation_type(CS_TYPE_UTF8MB4_BIN);
  const ObString text("alpha beta alpha");
  ObFTWordMap words;
  assert(words.create(17, ObMemAttr("RuntimeUnit")) == OB_SUCCESS);
  {
    TokenizeBudgetAllocator pressure;
    void *reserved = pressure.alloc(TokenizeBudgetAllocator::LIMIT - 4096);
    assert(reserved);
    ObFTParseHelper helper;
    assert(helper.init(&output, config.parser_, config.property_, true, &pressure) == OB_SUCCESS);
    int64_t count = 0;
    assert(helper.segment(meta, text.ptr(), text.length(), count, words) == OB_SUCCESS);
    assert(pressure.exhausted() && count == 3 && words.size() == 2);
    words.reuse(); helper.reset(); pressure.free(reserved);
    assert(pressure.total() == 0);
  }
  std::vector<TokenizeSessionState *> states;
  ObArenaAllocator owner("RuntimeOwner");
  while (auto *state = TokenizeSessionState::create()) { states.push_back(state); }
  assert(states.size() > 1 && states.size() < 128);
  auto *state = states.back(); states.pop_back();
  assert(state->try_acquire() && !state->try_acquire());
  TokenizeConfigKey key;
  char parser[] = "beng"; key.parser_ = ObString(4, parser); key.arg_count_ = 2;
  key.collation_ = CS_TYPE_UTF8MB4_BIN;
  state->remember(key, config);
  parser[0] = 'x';
  TokenizeConfigKey lookup = key; lookup.parser_ = ObString("beng");
  assert(state->find(lookup));
  lookup.collation_ = CS_TYPE_UTF8MB4_GENERAL_CI; assert(!state->find(lookup));
  lookup.collation_ = CS_TYPE_UTF8MB4_BIN;
  for (int i = 0; i < 20; ++i) {
    lookup.sql_mode_ = i; state->remember(lookup, config); assert(state->find(lookup));
  }
  for (int i = 0; i < 50; ++i) {
    assert(state->prepare(config, output, text.length()) == OB_SUCCESS);
    int64_t count = 0;
    assert(state->helper().segment(meta, text.ptr(), text.length(), count, state->words()) == OB_SUCCESS);
    assert(count == 3 && state->words().size() == 2);
    state->release(); output.reset(); assert(state->try_acquire());
  }
  // Changing collation invalidates the iterator without changing the typed
  // parser configuration. The next segment must create a fresh iterator.
  assert(ObCharset::get_charset(CS_TYPE_UTF8MB4_BIN)
      != ObCharset::get_charset(CS_TYPE_UTF8MB4_GENERAL_CI));
  for (int i = 0; i < 8; ++i) {
    meta.set_collation_type(i % 2 ? CS_TYPE_UTF8MB4_BIN : CS_TYPE_UTF8MB4_GENERAL_CI);
    assert(state->prepare(config, output, text.length()) == OB_SUCCESS);
    int64_t count = 0;
    assert(state->helper().segment(meta, text.ptr(), text.length(), count, state->words()) == OB_SUCCESS);
    assert(count == 3 && state->words().size() == 2);
    state->release(); output.reset(); assert(state->try_acquire());
  }
  meta.set_collation_type(CS_TYPE_UTF8MB4_BIN);
  state->release(); TokenizeSessionState::destroy(state);
  for (auto *s : states) { TokenizeSessionState::destroy(s); }
  auto *again = TokenizeSessionState::create(); assert(again);
  TokenizeSessionState::destroy(again);
  words.destroy();

  assert(ObKVGlobalCache::get_instance().init(1024, 256L * 1024 * 1024) == OB_SUCCESS);
  assert(ObDictCache::get_instance().init("runtime_unit_dict") == OB_SUCCESS);
  ObFTDictHub *hub = nullptr;
  assert(ObFTParseData::instance().get_dict_hub(hub) == OB_SUCCESS);
  DictionarySnapshot *old = nullptr;
  assert(hub->acquire_snapshot(old) == OB_SUCCESS);
  const int64_t epoch = old->epoch();
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) threads.emplace_back([&] {
    for (int j = 0; j < 100; ++j) {
      DictionarySnapshot *view = nullptr;
      assert(hub->acquire_snapshot(view) == OB_SUCCESS && view == old);
      view->release();
    }
  });
  for (auto &thread : threads) thread.join();
  threads.clear();
  std::atomic<bool> go{false};
  for (int i = 0; i < 4; ++i) threads.emplace_back([&] {
    while (!go.load()) { std::this_thread::yield(); }
    for (int j = 0; j < 200; ++j) {
      DictionarySnapshot *view = nullptr;
      assert(hub->acquire_snapshot(view) == OB_SUCCESS && view->epoch() >= epoch);
      bool found = false;
      assert(view->main()->match(ObString("数据库"), found) == OB_SUCCESS);
      view->release();
    }
  });
  go.store(true);
  for (int i = 0; i < 20; ++i) { hub->invalidate_snapshot(); }
  for (auto &thread : threads) thread.join();
  bool before = false, after = false;
  assert(old->main()->match(ObString("数据库"), before) == OB_SUCCESS);
  hub->invalidate_snapshot();
  DictionarySnapshot *next = nullptr;
  assert(hub->acquire_snapshot(next) == OB_SUCCESS && next->epoch() > epoch && next != old);
  assert(old->main()->match(ObString("数据库"), after) == OB_SUCCESS && before == after);
  next->release(); old->release();
  // Epoch mismatch takes a separate iterator-replacement branch. Keep the
  // same helper alive while replacing the published dictionary snapshot.
  {
    TokenizeConfig ik;
    assert(ik.parser_.init(ObString("ik")) == OB_SUCCESS);
    ObFTParserJsonProps ik_props;
    assert(ik_props.init() == OB_SUCCESS);
    assert(ik_props.rebuild_props_for_ddl(ObString("ik.1"), CS_TYPE_UTF8MB4_BIN, false) == OB_SUCCESS);
    assert(ik.property_.parse_for_parser_helper(ik.parser_, ik_props, false) == OB_SUCCESS);
    ObFTParseHelper helper;
    assert(helper.init(&output, ik.parser_, ik.property_, true) == OB_SUCCESS);
    ObFTWordMap ik_words;
    assert(ik_words.create(17, ObMemAttr("RuntimeUnit")) == OB_SUCCESS);
    const ObString ik_text("数据库全文索引");
    int64_t expected_count = 0, expected_size = 0;
    for (int i = 0; i < 8; ++i) {
      helper.set_output_allocator(&output);
      int64_t count = 0;
      assert(helper.segment(meta, ik_text.ptr(), ik_text.length(), count, ik_words) == OB_SUCCESS);
      if (i == 0) { expected_count = count; expected_size = ik_words.size(); }
      assert(count > 0 && count == expected_count && ik_words.size() == expected_size);
      ik_words.reuse(); helper.release_document(); output.reset();
      hub->invalidate_snapshot();
    }
  }
  ObFTParseData::deinit_global();
  ObDictCache::get_instance().destroy();
  ObKVGlobalCache::get_instance().destroy();
  std::puts("PASS runtime allocator, budget fallback, owned keys, leases, reuse, quota, snapshot publication, invalidation and iterator replacement");
}
