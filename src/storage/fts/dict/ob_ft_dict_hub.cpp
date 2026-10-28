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

#define USING_LOG_PREFIX STORAGE_FTS

#include "storage/fts/dict/ob_ft_dict_hub.h"

#include "lib/ob_errno.h"
#include "lib/oblog/ob_log_module.h"
#include "lib/utility/ob_macro_utils.h"
#include "storage/fts/dict/ob_ft_cache_container.h"
#include "storage/fts/dict/ob_ft_dict_def.h"
#include "storage/fts/dict/ob_ft_range_dict.h"
namespace oceanbase
{
namespace storage
{
namespace { int64_t dictionary_epoch_sequence = 0; }

int64_t ObFTDictHub::global_dictionary_epoch()
{
  return ATOMIC_LOAD(&dictionary_epoch_sequence);
}

DictionarySnapshot::DictionarySnapshot(int64_t epoch)
  : references_(1), epoch_(epoch), allocator_("FTDictSnapshot"),
    main_cache_(allocator_), quantifier_cache_(allocator_), stop_cache_(allocator_),
    main_(nullptr), quantifier_(nullptr), stop_(nullptr)
{}

DictionarySnapshot::~DictionarySnapshot()
{
  if (nullptr != main_) { main_->~ObIFTDict(); }
  if (nullptr != quantifier_) { quantifier_->~ObIFTDict(); }
  if (nullptr != stop_) { stop_->~ObIFTDict(); }
}

void DictionarySnapshot::release()
{
  if (0 == ATOMIC_SAF(&references_, 1)) {
    this->~DictionarySnapshot();
    common::ob_free(this);
  }
}

int DictionarySnapshot::build(ObFTDictHub &hub, ObFTDictDesc desc,
                              ObFTCacheRangeContainer &cache, ObIFTDict *&dict)
{
  int ret = hub.load_cache(desc, cache);
  if (OB_ENTRY_NOT_EXIST == ret) { ret = hub.build_cache(desc, cache); }
  if (OB_FAIL(ret)) {
  } else if (OB_ISNULL(dict = OB_NEWx(ObFTRangeDict, &allocator_, allocator_, &cache, desc))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(dict->init())) {
  }
  return ret;
}

int DictionarySnapshot::init(ObFTDictHub &hub)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(build(hub, ObFTDictDesc("main_dict", ObFTDictType::DICT_IK_MAIN,
                   CHARSET_UTF8MB4, CS_TYPE_UTF8MB4_BIN), main_cache_, main_))) {
  } else if (OB_FAIL(build(hub, ObFTDictDesc("quan_dict", ObFTDictType::DICT_IK_QUAN,
                          CHARSET_UTF8MB4, CS_TYPE_UTF8MB4_BIN), quantifier_cache_, quantifier_))) {
  } else if (OB_FAIL(build(hub, ObFTDictDesc("stopword", ObFTDictType::DICT_IK_STOP,
                          CHARSET_UTF8MB4, CS_TYPE_UTF8MB4_BIN), stop_cache_, stop_))) {
  }
  return ret;
}

int ObFTDictHub::acquire_snapshot(DictionarySnapshot *&snapshot)
{
  int ret = OB_SUCCESS;
  snapshot = nullptr;
  std::lock_guard<std::mutex> guard(snapshot_lock_);
  if (!is_inited_) {
    ret = OB_NOT_INIT;
  } else if (nullptr == snapshot_) {
    void *mem = common::ob_malloc(sizeof(DictionarySnapshot), ObMemAttr("FTDictSnapshot"));
    if (nullptr == mem) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      DictionarySnapshot *next = new (mem) DictionarySnapshot(dictionary_epoch());
      if (OB_FAIL(next->init(*this))) { next->release(); }
      else { snapshot_ = next; }
    }
  }
  if (OB_SUCC(ret)) { snapshot_->retain(); snapshot = snapshot_; }
  return ret;
}

void ObFTDictHub::invalidate_snapshot()
{
  std::lock_guard<std::mutex> guard(snapshot_lock_);
  ATOMIC_STORE(&epoch_, ATOMIC_AAF(&dictionary_epoch_sequence, 1));
  if (nullptr != snapshot_) { snapshot_->release(); snapshot_ = nullptr; }
}

int ObFTDictHub::init()
{
  static constexpr int K_MAX_DICT_BUCKET = 128; // for now, only built-in dicts.
  int ret = OB_SUCCESS;
  if (OB_FAIL(dict_map_.create(K_MAX_DICT_BUCKET, "dict_map"))) {
  } else if (OB_FAIL(rw_dict_lock_.init(K_MAX_DICT_BUCKET))) {
  } else {
    invalidate_snapshot();
    is_inited_ = true;
  }
  return ret;
};

int ObFTDictHub::destroy()
{
  int ret = OB_SUCCESS;
  is_inited_ = false;
  invalidate_snapshot();
  return ret;
}
int ObFTDictHub::build_cache(const ObFTDictDesc &desc, ObFTCacheRangeContainer &container)
{
  int ret = OB_SUCCESS;
  ObFTDictInfoKey key(static_cast<uint64_t>(desc.type_));
  ObFTDictInfo info;
  container.reset();

  if (!is_inited_) {
    ret = OB_NOT_INIT;
  } else {
    ObBucketHashWLockGuard guard(rw_dict_lock_, key.hash());

    // try if valid with no recursive lock
    if (OB_FAIL(get_dict_info(key, info))) {
      if (OB_HASH_NOT_EXIST == ret) {
        // dict not exist, make new one, by caller
        ret = OB_ENTRY_NOT_EXIST;
      } else {
      }
    } else if (OB_FAIL(ObFTRangeDict::try_load_cache(desc, info.range_count_, container))) {
      if (OB_ENTRY_NOT_EXIST == ret) {
      } else {
      }
    }

    if (OB_FAIL(ret)) {
      if (OB_ENTRY_NOT_EXIST == ret) {
        if (OB_FAIL(ObFTRangeDict::build_cache_from_ik_dict(desc, container))) {
        } else if (FALSE_IT(info.range_count_ = container.get_handles().size())) {
        } else if (OB_FAIL(put_dict_info(key, info))) {
        }
      }
    }
  }
  return ret;
}

int ObFTDictHub::load_cache(const ObFTDictDesc &desc, ObFTCacheRangeContainer &container)
{
  int ret = OB_SUCCESS;
  ObFTDictInfo info;
  container.reset();
  ObFTDictInfoKey key(static_cast<uint64_t>(desc.type_));
  if (!is_inited_) {
    ret = OB_NOT_INIT;
  } else {
    {
      ObBucketHashRLockGuard guard(rw_dict_lock_, key.hash());
      if (OB_FAIL(get_dict_info(key, info))) {
        if (OB_HASH_NOT_EXIST == ret) {
          // dict not exist, make new one, by caller
          ret = OB_ENTRY_NOT_EXIST;
        } else {
        }
      }
    }
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObFTRangeDict::try_load_cache(desc, info.range_count_, container))) {
      if (OB_ENTRY_NOT_EXIST == ret) {
        // dict not exist, make new one, by caller
      } else {
      }
    }
  }

  return ret;
}


int ObFTDictHub::get_dict_info(const ObFTDictInfoKey &key, ObFTDictInfo &info)
{
  int ret = OB_SUCCESS;

  if (OB_FAIL(dict_map_.get_refactored(key, info))) {
    if (OB_HASH_NOT_EXIST != ret) {
    }
  }

  return ret;
}

int ObFTDictHub::put_dict_info(const ObFTDictInfoKey &key, const ObFTDictInfo &info)
{
  int ret = OB_SUCCESS;
  const int cover_exist_flag = 1;
  if (OB_FAIL(dict_map_.set_refactored(key, info, cover_exist_flag))) {
  }

  return ret;
}
} //  namespace storage
} //  namespace oceanbase
