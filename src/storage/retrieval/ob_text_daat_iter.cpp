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

#define USING_LOG_PREFIX STORAGE

#include "ob_text_daat_iter.h"

namespace oceanbase
{
namespace storage
{
int ObTextDaaTIter::init(const ObTextDaaTParam &param)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(param.base_param_) || OB_ISNULL(param.dim_iters_) || OB_ISNULL(param.allocator_)
      || OB_ISNULL(param.relevance_collector_)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ObSRDaaTIterImpl::init(*param.base_param_, *param.dim_iters_,
                                            *param.allocator_, *param.relevance_collector_))) {
  } else if (param.base_param_->need_project_relevance()
             && OB_FAIL(bm25_param_estimator_.init(param.bm25_param_est_ctx_))) {
  } else {
    mode_flag_ = param.mode_flag_;
    function_lookup_mode_ = param.function_lookup_mode_;
    const auto &meta = iter_param_->id_proj_expr_->datum_meta_;
    id_merge_enabled_ = param.allow_id_merge_ && mode_flag_ == sql::ObMatchAgainstMode::NATURAL_LANGUAGE_MODE
        && !function_lookup_mode_ && !iter_param_->need_project_relevance()
        && nullptr == iter_param_->relevance_expr_ && !iter_param_->need_filter()
        && !iter_param_->need_pushdown_topk() && dim_iters_->count() > 0
        && dim_iters_->count() <= MAX_ID_MERGE_DIMS
        && (meta.type_ == ObUInt64Type || (meta.type_ == ObVarcharType && meta.cs_type_ == CS_TYPE_BINARY));
    if (id_merge_enabled_) {
      id_cmp_ = ObDatumFuncs::get_basic_func(meta.type_, meta.cs_type_)->null_first_cmp_;
      reuse_id_cursors();
    }
  }
  return ret;
}

void ObTextDaaTIter::reset()
{
  reuse_id_cursors();
  id_merge_enabled_ = false;
  id_cmp_ = nullptr;
  bm25_param_estimator_.reset();
  // this class can know the type of dim_iters_, but ObSRDaaTIterImpl maybe not
  if (OB_NOT_NULL(dim_iters_)) {
    for (int64_t i = 0; i < dim_iters_->count(); ++i) {
      static_cast<ObTextRetrievalDaaTTokenIter *>(dim_iters_->at(i))->reset();
    }
  }
  ObSRDaaTIterImpl::reset();
}

void ObTextDaaTIter::reuse(const bool switch_tablet)
{
  reuse_id_cursors();
  if ((OB_NOT_NULL(dim_iters_) && 0 == dim_iters_->count())) {
    // do nothing
  } else {
    bm25_param_estimator_.reuse(switch_tablet);
  }
  if (OB_NOT_NULL(dim_iters_)) {
    for (int64_t i = 0; i < dim_iters_->count(); ++i) {
      static_cast<ObTextRetrievalDaaTTokenIter *>(dim_iters_->at(i))->reuse();
    }
  }
  ObSRDaaTIterImpl::reuse(switch_tablet);
}

void ObTextDaaTIter::reuse_id_cursors()
{
  for (int64_t i = 0; i < MAX_ID_MERGE_DIMS; ++i) {
    id_cursors_[i] = IdCursor();
  }
}

int ObTextDaaTIter::get_next_rows(const int64_t capacity, int64_t &count)
{
  return id_merge_enabled_ ? merge_docids(capacity, count)
                           : ObSRDaaTIterImpl::get_next_rows(capacity, count);
}

int ObTextDaaTIter::merge_docids(const int64_t capacity, int64_t &count)
{
  int ret = OB_SUCCESS;
  count = 0;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (OB_UNLIKELY(capacity < 0)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (iter_param_->limit_param_->is_valid()
             && output_row_cnt_ >= iter_param_->limit_param_->limit_) {
    ret = OB_ITER_END;
  } else {
    const int64_t real_capacity = MIN(capacity, iter_param_->max_batch_size_);
    while (OB_SUCC(ret) && count < real_capacity) {
      int64_t smallest = -1;
      uint64_t matches = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < dim_iters_->count(); ++i) {
        IdCursor &cursor = id_cursors_[i];
        if (!cursor.ended_ && cursor.pos_ == cursor.count_) {
          cursor.pos_ = 0;
          if (OB_FAIL(static_cast<ObTextRetrievalDaaTTokenIter *>(dim_iters_->at(i))
                  ->next_docid_batch(cursor.ids_, cursor.count_))) {
            if (OB_ITER_END == ret) {
              cursor.ended_ = true;
              ret = OB_SUCCESS;
            }
          } else if (OB_UNLIKELY(cursor.count_ <= 0 || nullptr == cursor.ids_)) {
            ret = OB_ERR_UNEXPECTED;
          }
        }
        if (OB_SUCC(ret) && !cursor.ended_) {
          int cmp = -1;
          if (smallest >= 0) {
            const IdCursor &min_cursor = id_cursors_[smallest];
            ret = id_cmp_(cursor.ids_[cursor.pos_].get_datum(),
                min_cursor.ids_[min_cursor.pos_].get_datum(), cmp, nullptr);
          }
          if (OB_FAIL(ret)) {
          } else if (cmp < 0) {
            smallest = i;
            matches = 1ULL << i;
          } else if (cmp == 0) {
            matches |= 1ULL << i;
          }
        }
      }
      if (OB_FAIL(ret)) {
      } else if (smallest < 0) {
        ret = OB_ITER_END;
      } else {
        const IdCursor &min_cursor = id_cursors_[smallest];
        const ObDatum &id = min_cursor.ids_[min_cursor.pos_].get_datum();
        // Cache before any stream can refill and overwrite its borrowed buffer.
        if (OB_FAIL(cache_result(count, id, 0.0))) {
        }
        for (int64_t i = 0; i < dim_iters_->count(); ++i) {
          if (matches & (1ULL << i)) {
            ++id_cursors_[i].pos_;
          }
        }
      }
    }
    if ((OB_SUCC(ret) || ret == OB_ITER_END) && count > 0) {
      const int project_ret = project_results(count);
      if (OB_SUCCESS != project_ret) {
        ret = project_ret;
      }
    }
  }
  return ret;
}

int ObTextDaaTIter::pre_process()
{
  int ret = OB_SUCCESS;
  if (dim_iters_->count() == 0) {
    ret = OB_ITER_END;
  } else if (iter_param_->need_project_relevance()) {
    if (OB_FAIL(bm25_param_estimator_.do_estimation(*iter_param_->eval_ctx_))) {
    }
  }
  return ret;
}

ObTextBMWIter::ObTextBMWIter()
  : ObSRBMWIterImpl(),
    bm25_param_estimator_() {}

void ObTextBMWIter::reuse(const bool switch_tablet)
{
  bm25_param_estimator_.reuse(switch_tablet);
  if (OB_NOT_NULL(dim_iters_)) {
    for (int64_t i = 0; i < dim_iters_->count(); ++i) {
      static_cast<ObTextRetrievalBlockMaxIter *>(dim_iters_->at(i))->reuse();
    }
  }
  ObSRBMWIterImpl::reuse(switch_tablet);
}

void ObTextBMWIter::reset()
{
  bm25_param_estimator_.reset();
  if (OB_NOT_NULL(dim_iters_)) {
    for (int64_t i = 0; i < dim_iters_->count(); ++i) {
      static_cast<ObTextRetrievalBlockMaxIter *>(dim_iters_->at(i))->reset();
    }
  }
  ObSRBMWIterImpl::reset();
}

int ObTextBMWIter::init(const ObTextDaaTParam &param)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(param.base_param_) || OB_ISNULL(param.dim_iters_) || OB_ISNULL(param.allocator_)
      || OB_ISNULL(param.relevance_collector_)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ObSRBMWIterImpl::init(*param.base_param_, *param.dim_iters_,
                                           *param.allocator_, *param.relevance_collector_))) {
  } else if (param.base_param_->need_project_relevance()
             && OB_FAIL(bm25_param_estimator_.init(param.bm25_param_est_ctx_))) {
  }
  return ret;
}

int ObTextBMWIter::get_next_rows(const int64_t capacity, int64_t &count)
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (dim_iters_->count() == 0) {
    ret = OB_ITER_END;
  } else if (OB_FAIL(bm25_param_estimator_.do_estimation(*iter_param_->eval_ctx_))) {
  }

  if (FAILEDx(ObSRBMWIterImpl::get_next_rows(capacity, count))) {
    if (OB_UNLIKELY(OB_ITER_END != ret)) {
    }
  }
  return ret;
}

int ObTextBMWIter::init_before_wand_process()
{
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(!bm25_param_estimator_.is_estimated())) {
    ret = OB_ERR_UNEXPECTED;
  }

  for (int64_t i = 0; OB_SUCC(ret) && i < dim_iters_->count(); ++i) {
    ObTextRetrievalBlockMaxIter *block_max_iter = static_cast<ObTextRetrievalBlockMaxIter *>(dim_iters_->at(i));
    if (OB_FAIL(block_max_iter->init_block_max_iter(
        bm25_param_estimator_.get_total_doc_cnt(), bm25_param_estimator_.get_avg_doc_token_cnt()))) {
    }
  }
  return ret;
}

} // namespace storage
} // namespace oceanbase
