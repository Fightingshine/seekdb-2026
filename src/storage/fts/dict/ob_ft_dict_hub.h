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

#ifndef _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_
#define _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_

#include "lib/charset/ob_charset.h"
#include "lib/lock/ob_bucket_lock.h"
#include <mutex>
#include "lib/allocator/page_arena.h"
#include "storage/fts/dict/ob_ft_cache_container.h"
#include "storage/fts/dict/ob_ft_dict_def.h"

namespace oceanbase
{
namespace storage
{
class ObIFTDict;
class ObFTDictHub;

// One immutable view pins the complete built-in dictionary set. Lookup cursors
// belong to parsers, not to this shared object.
class DictionarySnapshot final
{
public:
  explicit DictionarySnapshot(int64_t epoch);
  ~DictionarySnapshot();
  int init(ObFTDictHub &hub);
  void retain() { ATOMIC_AAF(&references_, 1); }
  void release();
  int64_t epoch() const { return epoch_; }
  ObIFTDict *main() const { return main_; }
  ObIFTDict *quantifier() const { return quantifier_; }
  ObIFTDict *stop() const { return stop_; }
private:
  int build(ObFTDictHub &hub, ObFTDictDesc desc,
            ObFTCacheRangeContainer &cache, ObIFTDict *&dict);
  int64_t references_;
  const int64_t epoch_;
  common::ObArenaAllocator allocator_;
  ObFTCacheRangeContainer main_cache_;
  ObFTCacheRangeContainer quantifier_cache_;
  ObFTCacheRangeContainer stop_cache_;
  ObIFTDict *main_;
  ObIFTDict *quantifier_;
  ObIFTDict *stop_;
  DISALLOW_COPY_AND_ASSIGN(DictionarySnapshot);
};
// typedef uint64_t ObFTTableID;
// typedef ObFTTableID ObFTDictTableID;

class ObFTDictInfo
{
public:
  ObFTDictInfo()
      : name_(""),
        type_(ObFTDictType::DICT_TYPE_INVALID),
        charset_(CHARSET_INVALID),
        version_(0),
        range_count_(0)
  {
  }

public:
  char name_[2048]; // for now
  ObFTDictType type_;
  ObCharsetType charset_;
  int64_t version_; // in memory
  int32_t range_count_;
};

struct ObFTDictInfoKey
{
public:
  ObFTDictInfoKey()
      : type_(static_cast<uint64_t>(ObFTDictType::DICT_TYPE_INVALID))
  {
  } // default constructor
  ObFTDictInfoKey(const uint64_t type)
      : type_(type)
  {
  }
  int hash(uint64_t &hash_value) const
  {
    int ret = OB_SUCCESS;
    hash_value = hash();
    return ret;
  }

  uint64_t hash() const
  {
    uint64_t hash = 0;
    hash = common::murmurhash(&type_, sizeof(int64_t), hash);
    return hash;
  }

  bool operator==(const ObFTDictInfoKey &other) const
  {
    return type_ == other.type_;
  }

  int compare(const ObFTDictInfoKey &other) const
  {
    int ret = 0;
    if (0 == ret) {
      ret = type_ - other.type_;
    }
    return ret;
  }

private:
  uint64_t type_;
  // name
};

class ObFTCacheRangeContainer;
class ObFTDictHub
{
public:
  ObFTDictHub() : is_inited_(false), dict_map_(), rw_dict_lock_(), snapshot_(nullptr), epoch_(0) {}
  ~ObFTDictHub() {}

  int init();

  int destroy();

  int build_cache(const ObFTDictDesc &desc, ObFTCacheRangeContainer &container);

  int load_cache(const ObFTDictDesc &desc, ObFTCacheRangeContainer &container);
  int acquire_snapshot(DictionarySnapshot *&snapshot);
  // Semantic replacement/reset invalidates existing reusable parsers. Cache
  // eviction followed by reloading identical embedded bytes does not.
  void invalidate_snapshot();
  int64_t dictionary_epoch() const { return ATOMIC_LOAD(&epoch_); }
  // Monotonic across every hub in the process; bumps on each semantic dictionary
  // replacement. Used as a cache key so a rebuild elsewhere always misses.
  static int64_t global_dictionary_epoch();

private:
  int get_dict_info(const ObFTDictInfoKey &key, ObFTDictInfo &info);

  int put_dict_info(const ObFTDictInfoKey &key, const ObFTDictInfo &info);


private:
  bool is_inited_;
  // holds info of dict
  hash::ObHashMap<ObFTDictInfoKey, ObFTDictInfo> dict_map_;
  ObBucketLock rw_dict_lock_;
  std::mutex snapshot_lock_;
  DictionarySnapshot *snapshot_;
  int64_t epoch_;
};

} //  namespace storage
} //  namespace oceanbase

#endif // _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_
