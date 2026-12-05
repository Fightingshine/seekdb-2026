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

#define USING_LOG_PREFIX SQL_DAS
#include <algorithm>
#include <cmath>
#include "sql/das/iter/ob_das_sort_iter.h"
#include "sql/das/ob_das_attach_define.h"

namespace oceanbase
{
using namespace common;
namespace sql
{

int ObDASSortIter::inner_init(ObDASIterParam &param)
{
  int ret = OB_SUCCESS;
  if (param.type_ != ObDASIterType::DAS_ITER_SORT) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    lib::ContextParam context_param;
    context_param.set_mem_attr("DASSortIter", ObCtxIds::DEFAULT_CTX_ID)
        .set_properties(lib::USE_TL_PAGE_OPTIONAL);
    if (OB_FAIL(CURRENT_CONTEXT->CREATE_CONTEXT(sort_memctx_, context_param))) {
    } else {
      ObDASSortIterParam &sort_param = static_cast<ObDASSortIterParam&>(param);
      sort_ctdef_ = sort_param.sort_ctdef_;
      need_rewind_ = sort_param.need_rewind_;
      need_distinct_ = sort_param.need_distinct_;
      child_ = sort_param.child_;
      // init top-n parameter
      if ((nullptr != sort_ctdef_->limit_expr_ || nullptr != sort_ctdef_->offset_expr_)
          && sort_param.limit_param_.is_valid()) {
        ret = OB_ERR_UNEXPECTED;
      } else if (sort_param.limit_param_.is_valid()) {
        limit_param_ = sort_param.limit_param_;
      } else {
        if (nullptr != sort_ctdef_->limit_expr_) {
          ObDatum *limit_datum = nullptr;
          if (OB_FAIL(sort_ctdef_->limit_expr_->eval(*eval_ctx_, limit_datum))) {
          } else {
            limit_param_.limit_ = (limit_datum->is_null() || limit_datum->get_int() < 0) ? 0 : limit_datum->get_int();
          }
        }
        if (nullptr != sort_ctdef_->offset_expr_) {
          ObDatum *offset_datum = nullptr;
          if (OB_FAIL(sort_ctdef_->offset_expr_->eval(*eval_ctx_, offset_datum))) {
          } else if (offset_datum->is_null()) {
            limit_param_.limit_ = 0;
            limit_param_.offset_ = 0;
          } else {
            limit_param_.offset_ = offset_datum->get_int() < 0 ? 0 : offset_datum->get_int();
          }
        }
      }

      if (OB_FAIL(ret)) {
      } else if (OB_FAIL(append(sort_row_, sort_ctdef_->sort_exprs_))) {
      } else if (OB_FAIL(append_array_no_dup(sort_row_, *child_->get_output()))) {
      } else if (!(ranking_ = can_rank()) && OB_FAIL(init_sort_impl())) {
      }
    }
  }

  return ret;
}

int ObDASSortIter::init_sort_impl(bool full_sort)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(sort_memctx_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    ObIAllocator &allocator = sort_memctx_->get_arena_allocator();
    void *buf = nullptr;
    if (!need_distinct_) {
      if (OB_ISNULL(buf = allocator.alloc(sizeof(ObSortOpImpl)))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else {
        ObSortOpImpl *sort_impl = new (buf) ObSortOpImpl();
        sort_impl_ = static_cast<ObSortOpImpl *>(sort_impl);
      }
    } else {
      if (OB_ISNULL(buf = allocator.alloc(sizeof(ObUniqueSortImpl)))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else {
        ObUniqueSortImpl *sort_impl = new (buf) ObUniqueSortImpl();
        sort_impl_ = static_cast<ObSortOpImpl *>(sort_impl);  
      }
    }

    
    if (OB_SUCC(ret)) {
      const bool top_k_overflow = INT64_MAX - limit_param_.offset_ < limit_param_.limit_;
      const int64_t top_k = (!full_sort && limit_param_.is_valid() && !top_k_overflow)
                          ? (limit_param_.limit_ + limit_param_.offset_) : INT64_MAX;
      if (OB_FAIL(sort_impl_->init(&sort_ctdef_->sort_collations_,
                                        &sort_ctdef_->sort_cmp_funcs_,
                                        eval_ctx_,
                                        exec_ctx_,
                                        false,  // enable encode sort key
                                        false,  // is local order
                                        need_rewind_,  // need rewind
                                        0,      // part cnt
                                        top_k,
                                        sort_ctdef_->fetch_with_ties_))) {
      }
    }
  }

  return ret;
}

int ObDASSortIter::inner_reuse()
{
  int ret = OB_SUCCESS;
  if (OB_NOT_NULL(child_)) {
    if (OB_FAIL(child_->reuse())) {
    }
  }
  // TODO: check if we can reuse sort impl here
  // reset sort impl here since ObSortOpImpl::outputted_rows_cnt_ is not reset in reuse()
  if (OB_NOT_NULL(sort_impl_)) {
    sort_impl_->reset();
    sort_impl_->~ObSortOpImpl();
    sort_impl_ = nullptr;
  }
  if (OB_NOT_NULL(sort_memctx_))  {
    sort_memctx_->reset_remain_one_page();
  }
  ranked_rows_.reset();
  remaining_ = 0;
  next_ordinal_ = 0;
  ranking_ = false;
  sort_finished_ = false;
  output_row_cnt_ = 0;
  input_row_cnt_ = 0;
  fake_skip_ = nullptr;
  return ret;
}

int ObDASSortIter::inner_release()
{
  int ret = OB_SUCCESS;
  if (OB_NOT_NULL(sort_impl_))  {
    sort_impl_->reset();
    sort_impl_->~ObSortOpImpl();
    sort_impl_ = nullptr;
  }
  if (OB_NOT_NULL(sort_memctx_))  {
    sort_memctx_->reset_remain_one_page();
    DESTROY_CONTEXT(sort_memctx_);
    sort_memctx_ = nullptr;
  }
  ranked_rows_.reset();
  sort_row_.reset();
  return ret;
}

int ObDASSortIter::do_table_scan()
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(child_->do_table_scan())) {
  }
  return ret;
}

int ObDASSortIter::rescan()
{
  int ret = OB_SUCCESS;

  if (OB_FAIL(child_->rescan())) {
  } else {
    if (sort_impl_ != nullptr) {
      sort_impl_->reset();
      sort_impl_->~ObSortOpImpl();
      sort_impl_ = nullptr;
    }
    sort_memctx_->reset_remain_one_page();
    fake_skip_ = nullptr;
    ranked_rows_.reuse();
    remaining_ = 0;
    next_ordinal_ = 0;
    input_row_cnt_ = output_row_cnt_ = 0;
    sort_finished_ = false;
    if (!(ranking_ = can_rank())) {
      ret = init_sort_impl();
    }
  }
  return ret;
}

int ObDASSortIter::inner_get_next_row()
{
  int ret = OB_SUCCESS;
  if (limit_param_.limit_ >= 0 && output_row_cnt_ >= limit_param_.limit_) {
    ret = OB_ITER_END;
  } else if (!sort_finished_ && OB_FAIL(do_sort(false))) {
  } else if (ranking_) {
    int64_t count = 0;
    ret = next_ranked(count, 1);
  } else {
    bool got_row = false;
    while (OB_SUCC(ret) && !got_row) {
      if (OB_FAIL(sort_impl_->get_next_row(sort_row_))) {
        if (OB_UNLIKELY(OB_ITER_END != ret)) {
        }
      } else {
        ++input_row_cnt_;
        if (input_row_cnt_ > limit_param_.offset_) {
          got_row = true;
          ++output_row_cnt_;
        }
      }
    }
  }
  return ret;
}

int ObDASSortIter::inner_get_next_rows(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  if (limit_param_.limit_ >= 0 && output_row_cnt_ >= limit_param_.limit_) {
    ret = OB_ITER_END;
  } else if (!sort_finished_ && OB_FAIL(do_sort(true))) {
  } else if (ranking_) {
    ret = next_ranked(count, capacity);
  } else {
    if (input_row_cnt_ == 0 && limit_param_.limit_ > 0 && limit_param_.offset_ > 0)  {
      int64_t need_offset_count = limit_param_.offset_;
      while (OB_SUCC(ret) && need_offset_count > 0) {
        int64_t got_count = 0;
        if (OB_FAIL(sort_impl_->get_next_batch(sort_row_, OB_MIN(need_offset_count, capacity), got_count))) {
          if (OB_UNLIKELY(OB_ITER_END != ret)) {
          }
        }
        input_row_cnt_ += got_count;
        need_offset_count = need_offset_count - got_count;
        got_count = 0;
      }
      if (OB_SUCC(ret)) {
        if (OB_LIKELY(need_offset_count == 0) && OB_LIKELY(input_row_cnt_ == limit_param_.offset_)) {
        } else {
          ret = OB_ERR_UNEXPECTED;
        }
      }
      output_row_cnt_ += count;
      if (OB_FAIL(ret)) {
      } else if (limit_param_.limit_ > 0 && (output_row_cnt_ >= limit_param_.limit_)) {
        ret = OB_ITER_END;
      }
    }
    if (OB_SUCC(ret)) {
      int64_t min_capacity = limit_param_.limit_ > 0 ? OB_MIN(capacity, limit_param_.limit_ - output_row_cnt_) : capacity;
      if (OB_FAIL(sort_impl_->get_next_batch(sort_row_, min_capacity, count))) {
        if (OB_UNLIKELY(OB_ITER_END != ret)) {
        }
      }
      output_row_cnt_ += count;
      if (OB_FAIL(ret)) {
      } else if (limit_param_.limit_ > 0 && (output_row_cnt_ >= limit_param_.limit_)) {
        ret = OB_ITER_END;
      }
    }
  }
  return ret;
}

// A data-table filter above this sort may require arbitrarily many postings.
// Heapify the narrow score/id projection once and extract only the requested
// prefix. Keep the spillable sorter for larger inputs and other key shapes.
bool ObDASSortIter::can_rank() const
{
  constexpr int64_t max_rows = 4 * 1024 * 1024 / sizeof(RankedRow);
  const bool finite = !sort_ctdef_->fetch_with_ties_ && limit_param_.limit_ > 0 &&
      limit_param_.offset_ >= 0 && limit_param_.offset_ <= max_rows - limit_param_.limit_;
  return !need_distinct_ && (!limit_param_.is_valid() || finite) && sort_row_.count() == 2
      && sort_ctdef_->sort_collations_.count() == 1
      && sort_ctdef_->sort_collations_.at(0).field_idx_ == 0
      && sort_row_.at(0)->datum_meta_.type_ == ObDoubleType
      && (sort_row_.at(0)->datum_meta_.scale_ <= SCALE_UNKNOWN_YET
          || sort_row_.at(0)->datum_meta_.scale_ >= OB_NOT_FIXED_SCALE)
      && !sort_row_.at(0)->is_const_expr() && !sort_row_.at(1)->is_const_expr()
      && (sort_row_.at(1)->datum_meta_.type_ == ObVarcharType ||
          ob_is_integer_type(sort_row_.at(1)->datum_meta_.type_));
}

int ObDASSortIter::flush_ranked_rows()
{
  int ret = init_sort_impl(true);
  using StoredRow = ObChunkDatumStore::StoredRow;
  alignas(uint64_t) char buf[sizeof(StoredRow) + 2 * sizeof(ObDatum) + sizeof(RankedRow)];
  for (int64_t i = 0; OB_SUCC(ret) && i < ranked_rows_.count(); ++i) {
    const auto &r = ranked_rows_.at(i);
    ObDatum cells[2];
    cells[0].ptr_ = reinterpret_cast<const char *>(&r.score_);
    cells[0].pack_ = sizeof(double);
    cells[1].ptr_ = r.payload_;
    cells[1].pack_ = r.payload_size_;
    auto *sr = new (buf) StoredRow();
    const int64_t payload_size = 2 * sizeof(ObDatum) + sizeof(double) + r.payload_size_;
    if (OB_FAIL(sr->copy_shadow_datums(cells, 2, sr->payload_, payload_size,
                                       sizeof(StoredRow) + payload_size, 0))) {
    } else if (OB_FAIL(sort_impl_->add_stored_row(*sr))) {
    }
  }
  ranked_rows_.reset();
  ranking_ = false;
  return ret;
}

int ObDASSortIter::add_rank_batch(int64_t count)
{
  int ret = OB_SUCCESS;
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx_);
  guard.set_batch_size(count);
  constexpr int64_t max_rows = (4 * 1024 * 1024) / sizeof(RankedRow);
  const int64_t keep = limit_param_.is_valid() ? limit_param_.offset_ + limit_param_.limit_ : 0;
  const RankLess less{sort_ctdef_->sort_collations_.at(0).is_ascending_};
  auto better = [&less](const RankedRow &a, const RankedRow &b) { return less(b, a); };
  for (int64_t i = 0; OB_SUCC(ret) && i < count; ++i) {
    guard.set_batch_idx(i);
    ObDatum *score = nullptr;
    ObDatum *payload = nullptr;
    if (ranking_) {
      if (OB_FAIL(sort_row_.at(0)->eval(*eval_ctx_, score))) {
      } else if (OB_FAIL(sort_row_.at(1)->eval(*eval_ctx_, payload))) {
      } else if ((keep == 0 && ranked_rows_.count() >= max_rows) || score->is_null() || !std::isfinite(score->get_double())
                 || payload->pack_ > sizeof(RankedRow::payload_)) {
        ret = flush_ranked_rows();
      } else {
        RankedRow r{};
        r.score_ = score->get_double();
        r.ordinal_ = next_ordinal_++;
        r.payload_size_ = payload->len_;
        MEMCPY(r.payload_, payload->ptr_, r.payload_size_);
        if (keep == 0 || ranked_rows_.count() < keep) {
          if (OB_FAIL(ranked_rows_.push_back(r))) {
          } else if (keep > 0 && ranked_rows_.count() == keep) {
            auto *rows = &ranked_rows_.at(0);
            std::make_heap(rows, rows + keep, better);
          }
        } else {
          auto *rows = &ranked_rows_.at(0);
          if (better(r, rows[0])) {
            std::pop_heap(rows, rows + keep, better);
            rows[keep - 1] = r;
            std::push_heap(rows, rows + keep, better);
          }
        }
      }
    }
    if (OB_SUCC(ret) && !ranking_) {
      ret = sort_impl_->add_row(sort_row_);
    }
  }
  return ret;
}

int ObDASSortIter::next_ranked(int64_t &count, int64_t capacity)
{
  count = std::min(remaining_, capacity);
  if (count <= 0) { return OB_ITER_END; }
  auto *rows = &ranked_rows_.at(0);
  RankLess less{sort_ctdef_->sort_collations_.at(0).is_ascending_};
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx_);
  guard.set_batch_size(count);
  for (int64_t i = 0; i < count; ++i) {
    std::pop_heap(rows, rows + remaining_, less);
    auto &r = rows[--remaining_];
    guard.set_batch_idx(i);
    ObExpr &key = *sort_row_.at(0);
    ObExpr &project = *sort_row_.at(1);
    key.locate_datum_for_write(*eval_ctx_).set_double(r.score_);
    ObDatum &val = project.locate_expr_datum(*eval_ctx_);
    val.ptr_ = r.payload_;
    val.pack_ = r.payload_size_;
  }
  for (int64_t j = 0; j < sort_row_.count(); ++j) {
    ObExpr *expr = sort_row_.at(j);
    if (expr->is_batch_result()) {
      expr->get_evaluated_flags(*eval_ctx_).set_all(count);
    }
    expr->set_evaluated_projected(*eval_ctx_);
  }
  return OB_SUCCESS;
}

int ObDASSortIter::do_sort(bool is_vectorized)
{
  int ret = OB_SUCCESS;
  // The compact reader handles both batch and scalar input. If its size cap
  // is reached, the same input cursor feeds the ordinary external sorter.
  if (ranking_) {
    while (OB_SUCC(ret)) {
      int64_t size = is_vectorized ? 0 : 1;
      const int next = is_vectorized ? child_->get_next_rows(size, max_size_) : child_->get_next_row();
      if (next != OB_SUCCESS && next != OB_ITER_END) {
        ret = next;
      } else if (OB_FAIL(add_rank_batch(!is_vectorized && next == OB_ITER_END ? 0 : size))) {
      } else {
        ret = next;
      }
    }
  } else if (OB_LIKELY(is_vectorized)) {
    int64_t read_size = 0;
    if (OB_ISNULL(fake_skip_ = to_bit_vector(sort_memctx_->get_arena_allocator().alloc(ObBitVector::memory_size(max_size_))))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      fake_skip_->init(max_size_);
    }
    while (OB_SUCC(ret)) {
      read_size = 0;
      if (OB_FAIL(child_->get_next_rows(read_size, max_size_))) {
        if (OB_UNLIKELY(OB_ITER_END != ret)) {
        } else if (read_size != 0) {
          if (OB_FAIL(sort_impl_->add_batch(sort_row_, *fake_skip_, read_size, 0, nullptr))) {
          } else {
            ret = OB_ITER_END;
          }
        }
      } else if (OB_FAIL(sort_impl_->add_batch(sort_row_, *fake_skip_, read_size, 0, nullptr))) {
      }
    }
  } else {
    while (OB_SUCC(ret)) {
      if (OB_FAIL(child_->get_next_row())) {
        if (OB_UNLIKELY(OB_ITER_END != ret)) {
        }
      } else if (OB_FAIL(sort_impl_->add_row(sort_row_))) {
      }
    }
  }

  if (OB_LIKELY(OB_ITER_END == ret)) {
    ret = OB_SUCCESS;
    if (ranking_) {
      remaining_ = ranked_rows_.count();
      if (remaining_ > 1) {
        auto *rows = &ranked_rows_.at(0);
        RankLess less{sort_ctdef_->sort_collations_.at(0).is_ascending_};
        std::make_heap(rows, rows + remaining_, less);
        for (int64_t i = 0; i < limit_param_.offset_ && remaining_ > 0; ++i) {
          std::pop_heap(rows, rows + remaining_--, less);
        }
      } else if (limit_param_.offset_ > 0) {
        remaining_ = 0;
      }
      sort_finished_ = true;
    } else if (OB_FAIL(sort_impl_->sort())) {
    } else {
      sort_finished_ = true;
    }
  }

  return ret;
}

void ObDASSortIter::clear_evaluated_flag()
{
  OB_ASSERT(nullptr != child_);
  child_->clear_evaluated_flag();
}

}  // namespace sql
}  // namespace oceanbase
