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

#include "ob_sparse_daat_iter.h"

namespace oceanbase
{
namespace storage
{

// Each posting list owns one leaf. Interior nodes only carry the winning
// index and whether that id is unique within the subtree.
class PostingMergeTree final : public ObSRMergeHeap
{
  struct Head
  {
    ObSRMergeItem item_;
    uint64_t prefix_ = 0;
    uint64_t suffix_ = 0;
    TO_STRING_KV(K_(item), K_(prefix), K_(suffix));
  };
  struct Winner
  {
    int idx_ = -1;
    bool unique_ = true;
    TO_STRING_KV(K_(idx), K_(unique));
  };
public:
  PostingMergeTree(const ObFixedArray<const ObDatum *, ObIAllocator> &ids, bool numeric)
    : ids_(ids), numeric_(numeric), leaves_(1), active_(0), deferred_(-1) {}
  ObRowMergerType type() override { return ObRowMergerType::LOSER_TREE; }
  int init(int64_t capacity, int64_t count, ObIAllocator &alloc) override
  {
    int ret = OB_SUCCESS;
    heads_.set_allocator(&alloc);
    tree_.set_allocator(&alloc);
    if (capacity <= 0 || capacity > INT32_MAX / 2 || count != capacity) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      while (leaves_ < capacity) { leaves_ *= 2; }
      if (OB_FAIL(heads_.prepare_allocate(capacity))) {
      } else if (OB_FAIL(tree_.prepare_allocate(2L * leaves_))) {
      }
    }
    return ret;
  }
  bool is_inited() const override { return tree_.count() > 0; }
  int open(int64_t count) override { return count == heads_.count() ? OB_SUCCESS : OB_INVALID_ARGUMENT; }
  void reset() override { heads_.reset(); tree_.reset(); active_ = 0; leaves_ = 1; deferred_ = -1; }
  void reuse() override { std::fill_n(tree_.get_data(), tree_.count(), Winner{}); active_ = 0; deferred_ = -1; }
  int count() const override { return active_; }
  bool empty() const override { return active_ == 0; }
  bool is_unique_champion() const override { return tree_.get_data()[1].unique_; }
  int top(const ObSRMergeItem *&item) override
  {
    if (empty()) { return OB_EMPTY_RESULT; }
    item = &heads_.get_data()[tree_.get_data()[1].idx_].item_;
    return OB_SUCCESS;
  }
  // If only the champion advances in the next round, replace its leaf in
  // one traversal. A list that ends instead removes its existing leaf.
  void defer_unique(int64_t idx) { deferred_ = idx; }
  void exhaust(int64_t idx)
  {
    if (idx == deferred_) {
      update(idx, false);
      --active_;
      deferred_ = -1;
    }
  }
  int pop() override
  {
    if (empty()) { return OB_EMPTY_RESULT; }
    update(tree_.get_data()[1].idx_, false);
    --active_;
    return OB_SUCCESS;
  }
  int push(const ObSRMergeItem &item) override
  {
    const int64_t idx = item.iter_idx_;
    if (OB_UNLIKELY(idx < 0 || idx >= heads_.count() || (idx != deferred_ && tree_.get_data()[leaves_ + idx].idx_ >= 0))) {
      return OB_ERR_UNEXPECTED;
    }
    const ObDatum &id = *ids_.get_data()[idx];
    Head &head = heads_.get_data()[idx];
    head.item_ = item;
    head.prefix_ = 0;
    head.suffix_ = 0;
    if (!id.is_null()) {
      if (numeric_) {
        head.prefix_ = id.get_uint64();
      } else {
        head.prefix_ = load_prefix(id.ptr_, id.len_);
        if (id.len_ > sizeof(uint64_t)) {
          head.suffix_ = load_prefix(id.ptr_ + sizeof(uint64_t), id.len_ - sizeof(uint64_t));
        }
      }
    }
    update(idx, true);
    if (idx == deferred_) {
      deferred_ = -1;
    } else {
      ++active_;
    }
    return OB_SUCCESS;
  }
  int push_top(const ObSRMergeItem &item) override { return push(item); }
  int rebuild() override { return OB_SUCCESS; }

private:
  static uint64_t load_prefix(const char *ptr, uint32_t len)
  {
    uint64_t word = 0;
    if (len >= sizeof(word)) {
      MEMCPY(&word, ptr, sizeof(word));
    } else if (len > 0) {
      MEMCPY(&word, ptr, len);
    }
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    word = __builtin_bswap64(word);
#endif
    return word;
  }
  int compare(int left, int right) const
  {
    const ObDatum &a = *ids_.get_data()[left];
    const ObDatum &b = *ids_.get_data()[right];
    const uint64_t x = heads_.get_data()[left].prefix_;
    const uint64_t y = heads_.get_data()[right].prefix_;
    int cmp = 0;
    if (a.is_null() || b.is_null()) {
      cmp = static_cast<int>(b.is_null()) - static_cast<int>(a.is_null());
    } else if (x != y) {
      cmp = x < y ? -1 : 1;
    } else if (heads_.get_data()[left].suffix_ != heads_.get_data()[right].suffix_) {
      cmp = heads_.get_data()[left].suffix_ < heads_.get_data()[right].suffix_ ? -1 : 1;
    } else if (!numeric_) {
      constexpr uint32_t prefix_size = 2 * sizeof(uint64_t);
      const uint32_t n = std::min<uint32_t>(a.len_, b.len_);
      if (n > prefix_size) {
        cmp = MEMCMP(a.ptr_ + prefix_size, b.ptr_ + prefix_size, n - prefix_size);
      }
      if (cmp == 0) { cmp = static_cast<int>(a.len_) - static_cast<int>(b.len_); }
    }
    return cmp;
  }
  void update(int idx, bool present)
  {
    Winner *tree = tree_.get_data();
    int pos = leaves_ + idx;
    tree[pos] = {present ? idx : -1, true};
    while ((pos /= 2) > 0) {
      const Winner l = tree[pos * 2];
      const Winner r = tree[pos * 2 + 1];
      if (l.idx_ < 0) {
        tree[pos] = r;
      } else if (r.idx_ < 0) {
        tree[pos] = l;
      } else {
        const int cmp = compare(l.idx_, r.idx_);
        tree[pos] = cmp <= 0 ? l : r;
        // Equal ids accumulate in token index order, including for BM25.
        if (cmp == 0) { tree[pos].unique_ = false; }
      }
    }
  }
  const ObFixedArray<const ObDatum *, ObIAllocator> &ids_;
  ObFixedArray<Head, ObIAllocator> heads_;
  ObFixedArray<Winner, ObIAllocator> tree_;
  const bool numeric_;
  int leaves_;
  int active_;
  int deferred_;
};

ObSRMergeCmp::ObSRMergeCmp()
  : cmp_func_(nullptr),
    binary_string_(false),
    iter_ids_(nullptr),
    is_inited_(false)
{
}

int ObSRMergeCmp::init(
    sql::ObDatumMeta id_meta,
    const ObFixedArray<const ObDatum *, ObIAllocator> *iter_ids)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(iter_ids)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    iter_ids_ = iter_ids;
    common::ObDatumBasicFuncs *basic_funcs = ObDatumFuncs::get_basic_func(id_meta.type_, id_meta.cs_type_);
    binary_string_ = id_meta.type_ == ObVarcharType && id_meta.cs_type_ == CS_TYPE_BINARY;
    cmp_func_ = basic_funcs == nullptr ? nullptr : basic_funcs->null_first_cmp_;
    if (OB_ISNULL(cmp_func_)) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      is_inited_ = true;
    }
  }
  return ret;
}

int ObSRMergeCmp::cmp(
    const ObSRMergeItem &l,
    const ObSRMergeItem &r,
    int64_t &cmp_ret)
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else {
    int tmp_ret = 0;
    const ObDatum &lhs = get_id_datum(l.iter_idx_);
    const ObDatum &rhs = get_id_datum(r.iter_idx_);
    if (binary_string_ && !lhs.is_null() && !rhs.is_null() && lhs.len_ == rhs.len_) {
      cmp_ret = MEMCMP(lhs.ptr_, rhs.ptr_, lhs.len_);
    } else if (OB_FAIL(cmp_func_(lhs, rhs, tmp_ret, nullptr))) {
    } else {
      cmp_ret = tmp_ret;
    }
  }
  return ret;
}

ObSRDaaTIterImpl::ObSRDaaTIterImpl()
  : ObISparseRetrievalMergeIter(),
    iter_allocator_(nullptr),
    iter_param_(nullptr),
    dim_iters_(nullptr),
    merge_cmp_(),
    merge_heap_(nullptr),
    posting_tree_(nullptr),
    relevance_collector_(nullptr),
    iter_domain_ids_(),
    buffered_domain_ids_(),
    buffered_relevances_(),
    next_round_iter_idxes_(),
    next_round_cnt_(0),
    filter_nonzero_score_(false),
    set_datum_func_(nullptr)
{
}

int ObSRDaaTIterImpl::init(
    ObSparseRetrievalMergeParam &iter_param,
    ObIArray<ObISRDaaTDimIter *> &dim_iters,
    ObIAllocator &iter_allocator,
    ObSRDaaTRelevanceCollector &relevance_collector)
{
  int ret = OB_SUCCESS;
  if (IS_INIT) {
    ret = OB_INIT_TWICE;
  } else if (OB_UNLIKELY(iter_param.max_batch_size_ <= 0)) {
      ret = OB_ERR_UNEXPECTED;
  } else {
    iter_allocator_ = &iter_allocator;
    iter_param_ = &iter_param;
    dim_iters_ = &dim_iters;
    relevance_collector_ = &relevance_collector;
    const ObExpr *filter = iter_param.filter_expr_;
    filter_nonzero_score_ = iter_param.eval_ctx_->is_vectorized() && filter != nullptr
        && filter->type_ == T_OP_BOOL && filter->arg_cnt_ == 1
        && iter_param.relevance_proj_expr_ != nullptr && filter->args_[0] == iter_param.relevance_proj_expr_
        && iter_param.relevance_proj_expr_->datum_meta_.type_ == ObDoubleType;
    const int64_t max_batch_size = OB_MAX(iter_param_->eval_ctx_->max_batch_size_, iter_param_->max_batch_size_);
    if (iter_param_->id_proj_expr_->datum_meta_.type_ == common::ObUInt64Type) {
      set_datum_func_ = ObISparseRetrievalMergeIter::set_datum_int;
    } else {
      set_datum_func_ = ObISparseRetrievalMergeIter::set_datum_shallow;
    }
    if (OB_UNLIKELY(dim_iters.count() == 0)) {
    } else if (OB_NOT_NULL(iter_param_->dim_weights_) && dim_iters.count() != iter_param_->dim_weights_->count()) {
      ret = OB_ERR_UNEXPECTED;
    } else if (FALSE_IT(iter_domain_ids_.set_allocator(iter_allocator_))) {
    } else if (OB_FAIL(iter_domain_ids_.init(dim_iters.count()))) {
    } else if (OB_FAIL(iter_domain_ids_.prepare_allocate(dim_iters.count()))) {
    } else if (FALSE_IT(next_round_iter_idxes_.set_allocator(iter_allocator_))) {
    } else if (OB_FAIL(next_round_iter_idxes_.init(dim_iters.count()))) {
    } else if (OB_FAIL(next_round_iter_idxes_.prepare_allocate(dim_iters.count()))) {
    } else if (FALSE_IT(buffered_domain_ids_.set_allocator(iter_allocator_))) {
    } else if (OB_FAIL(buffered_domain_ids_.init(max_batch_size))) {
    } else if (OB_FAIL(buffered_domain_ids_.prepare_allocate(max_batch_size))) {
    } else if (FALSE_IT(buffered_relevances_.set_allocator(iter_allocator_))) {
    } else if (OB_FAIL(buffered_relevances_.init(max_batch_size))) {
    } else if (OB_FAIL(buffered_relevances_.prepare_allocate(max_batch_size))) {
    } else if (OB_FAIL(merge_cmp_.init(iter_param_->id_proj_expr_->datum_meta_, &iter_domain_ids_))) {
    } else if (OB_FAIL(init_merge_heap(dim_iters_->count()))) {
    } else {
      for (int64_t i = 0; i < dim_iters.count(); ++i) {
        next_round_iter_idxes_[i] = i;
      }
    }

    if (OB_SUCC(ret)) {
      next_round_cnt_ = dim_iters.count();
      input_row_cnt_ = 0;
      output_row_cnt_ = 0;
      is_inited_ = true;
    }
  }
  return ret;
}

void ObSRDaaTIterImpl::reset()
{
  if (OB_NOT_NULL(merge_heap_)) {
    merge_heap_->~ObSRMergeHeap();
    merge_heap_ = nullptr;
    posting_tree_ = nullptr;
  }
  if (OB_NOT_NULL(relevance_collector_)) {
    relevance_collector_->reset();
    relevance_collector_ = nullptr;
  }
  iter_domain_ids_.reset();
  buffered_domain_ids_.reset();
  buffered_relevances_.reset();
  next_round_iter_idxes_.reset();
  next_round_cnt_ = 0;
  input_row_cnt_ = 0;
  output_row_cnt_ = 0;
  is_inited_ = false;
}

void ObSRDaaTIterImpl::reuse(const bool switch_tablet)
{
  if (OB_NOT_NULL(dim_iters_)) {
    if (OB_NOT_NULL(merge_heap_)) {
      merge_heap_->reuse();
      merge_heap_->open(dim_iters_->count());
    }
    next_round_cnt_ = dim_iters_->count();
    for (int64_t i = 0; i < next_round_cnt_; ++i) {
      next_round_iter_idxes_[i] = i;
    }
  }
  if (OB_NOT_NULL(relevance_collector_)) {
    relevance_collector_->reuse();
  }
  input_row_cnt_ = 0;
  output_row_cnt_ = 0;
}

  int ObSRDaaTIterImpl::get_query_max_score(double &score)
  {
    int ret = OB_SUCCESS;
    score = 0.0;
    for (int64_t i = 0; OB_SUCC(ret) && i < dim_iters_->count(); ++i) {
      ObISRDaaTDimIter *dim_iter = dim_iters_->at(i);
      double dim_score = 0.0;
      if (OB_ISNULL(dim_iter) || OB_ISNULL(iter_param_->dim_weights_)) {
        ret = OB_ERR_UNEXPECTED;
      } else if (OB_FAIL(dim_iter->get_dim_max_score(dim_score))) {
      } else {
        score += dim_score * iter_param_->field_boost_ * iter_param_->dim_weights_->at(i);
      }
    }

    return ret;
  }

int ObSRDaaTIterImpl::get_next_row()
{
  int ret = OB_SUCCESS;
  int64_t count = 0;
  if (OB_FAIL(get_next_rows(1, count))) {
    if (OB_UNLIKELY(OB_ITER_END != ret)) {
    } else if (OB_UNLIKELY(count != 0)) {
      ret = OB_ERR_UNEXPECTED;
    }
  } else if (OB_UNLIKELY(count != 1)) {
    ret = OB_ERR_UNEXPECTED;
  }
  return ret;
}

int ObSRDaaTIterImpl::get_next_rows(const int64_t capacity, int64_t &count)
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (OB_UNLIKELY(0 == capacity)) {
    count = 0;
  } else if (0 == dim_iters_->count()) {
    ret = OB_ITER_END;
  } else if (iter_param_->limit_param_->is_valid() && output_row_cnt_ >= iter_param_->limit_param_->limit_) {
    ret = OB_ITER_END;
  } else if (OB_FAIL(pre_process())) {
    if (OB_UNLIKELY(OB_ITER_END != ret)) {
    } else {
      count = 0;
    }
  } else {
    count = 0;
    const int64_t real_capacity = MIN(capacity, iter_param_->max_batch_size_);
    while (OB_SUCC(ret) && count < real_capacity) {
      if (OB_FAIL(do_one_merge_round(count))) {
        if (OB_UNLIKELY(OB_ITER_END != ret)) {
        }
      }
    }

    if (OB_SUCC(ret) || OB_ITER_END == ret) {
      if (count > 0 && OB_FAIL(project_results(count))) {
      }
    }

  }
  return ret;
}

int ObSRDaaTIterImpl::pre_process()
{
  return OB_NOT_IMPLEMENT;
}

int ObSRDaaTIterImpl::do_one_merge_round(int64_t &count)
{
  int ret = OB_SUCCESS;
  bool need_project = true;
  double relevance = 0.0;
  const ObDatum *id_datum = nullptr;
  if (dim_iters_->count() == 1) {
    // One sorted posting list has no competing head. Keep match and score
    // evaluation identical, including boolean queries and field boosts.
    double score = 0.0;
    if (OB_FAIL(dim_iters_->get_data()[0]->next_posting(id_datum, score))) {
    } else {
      if (iter_param_->dim_weights_ != nullptr) {
        score = score * iter_param_->field_boost_ * iter_param_->dim_weights_->get_data()[0];
      }
      if (OB_FAIL(relevance_collector_->collect_one_dim(0, score))) {
      } else if (OB_FAIL(relevance_collector_->get_result(relevance, need_project))) {
      } else if (need_project) {
        ret = process_collected_row(*id_datum, relevance);
      }
    }
  } else if (OB_FAIL(fill_merge_heap())) {
    if (OB_UNLIKELY(OB_ITER_END != ret)) {
    }
  } else if (OB_FAIL(collect_dims_by_id(id_datum, relevance, need_project, true))) {
  }
  if (OB_SUCC(ret) && need_project && iter_param_->need_filter()) {
    if (filter_nonzero_score_) {
      // A collected relevance is a non-null double. BOOL(double) uses an
      // exact comparison with zero, including for negative and NaN values.
      need_project = relevance != 0.0;
    } else {
      ret = filter_on_demand(count, relevance, need_project);
    }
  }
  if (OB_SUCC(ret) && need_project) {
    ret = cache_result(count, *id_datum, relevance);
  }
  return ret;
}

int ObSRDaaTIterImpl::fill_merge_heap()
{
  int ret = OB_SUCCESS;
  ObSRMergeItem item;
  for (int64_t i = 0; OB_SUCC(ret) && i < next_round_cnt_; ++i) {
    const int64_t iter_idx = next_round_iter_idxes_.get_data()[i];
    ObISRDaaTDimIter *dim_iter = nullptr;
    if (OB_ISNULL(dim_iter = dim_iters_->get_data()[iter_idx])) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(dim_iter->next_posting(iter_domain_ids_.get_data()[iter_idx], item.relevance_))) {
      if (OB_UNLIKELY(OB_ITER_END != ret)) {
        LOG_WARN("fail to try load next batch dimension data", K(ret));\
      } else {
        if (posting_tree_ != nullptr) {
          posting_tree_->exhaust(iter_idx);
        }
        ret = OB_SUCCESS;
      }
    } else if (OB_NOT_NULL(iter_param_->dim_weights_) && FALSE_IT(item.relevance_ = item.relevance_ * iter_param_->field_boost_ * iter_param_->dim_weights_->at(iter_idx))) {
    } else if (FALSE_IT(item.iter_idx_ = iter_idx)) {
    } else if (OB_FAIL(posting_tree_ ? posting_tree_->push(item) : merge_heap_->push(item))) {
    } else {
      LOG_DEBUG("push item to merge heap", K(ret), K(i), K(iter_idx), K(next_round_cnt_), K(item), K(iter_domain_ids_[iter_idx]));
    }
  }

  if (OB_FAIL(ret)) {
  } else if (merge_heap_->empty()) {
    ret = OB_ITER_END;
  } else if (0 != next_round_cnt_ && OB_FAIL(merge_heap_->rebuild())) {
  } else {
    next_round_cnt_ = 0;
  }
  return ret;
}

int ObSRDaaTIterImpl::collect_dims_by_id(const ObDatum *&id_datum, double &relevance,
                                          bool &got_valid_id, bool defer_unique)
{
  int ret = OB_SUCCESS;

  const ObSRMergeItem *top_item = nullptr;
  bool curr_doc_end = false;
  int64_t iter_idx = 0;
  relevance = 0.0;
  got_valid_id = false;

  // The compact tree is final: instantiating this loop for its concrete
  // type keeps all top/pop and equal-id checks in the same call frame.
  auto collect = [&](auto *heap) {
    while (OB_SUCC(ret) && !heap->empty() && !curr_doc_end) {
      curr_doc_end = heap->is_unique_champion();
      if (OB_FAIL(heap->top(top_item))) {
      } else if (OB_FAIL(relevance_collector_->collect_one_dim(top_item->iter_idx_, top_item->relevance_))) {
      } else {
        iter_idx = top_item->iter_idx_;
        if (defer_unique && posting_tree_ != nullptr && curr_doc_end && next_round_cnt_ == 0) {
          posting_tree_->defer_unique(iter_idx);
        } else {
          ret = heap->pop();
        }
        if (OB_SUCC(ret)) {
          next_round_iter_idxes_.get_data()[next_round_cnt_++] = iter_idx;
        }
      }
    }
  };
  if (posting_tree_ != nullptr) {
    collect(posting_tree_);
  } else {
    collect(merge_heap_);
  }

  if (OB_SUCC(ret)) {
    id_datum = iter_domain_ids_.get_data()[iter_idx];
    if (OB_ISNULL(id_datum)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(relevance_collector_->get_result(relevance, got_valid_id))) {
    } else if (got_valid_id && OB_FAIL(process_collected_row(*id_datum, relevance))) {
    }
  }

  return ret;
}

int ObSRDaaTIterImpl::process_collected_row(const ObDatum &id_datum, const double relevance)
{
  return OB_SUCCESS;
}

int ObSRDaaTIterImpl::filter_on_demand(const int64_t count, const double relevance, bool &need_project)
{
  int ret = OB_SUCCESS;
  ObExpr *filter_expr = iter_param_->filter_expr_;
  ObExpr *relevance_proj_expr = iter_param_->relevance_proj_expr_;
  ObEvalCtx *eval_ctx = iter_param_->eval_ctx_;
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx);

  if (!iter_param_->need_filter()) {
    need_project = true;
  } else if (eval_ctx->is_vectorized()) {
    if (OB_UNLIKELY(count >= eval_ctx->max_batch_size_)) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      guard.set_batch_idx(count);
      ObDatum &relevance_proj_datum = relevance_proj_expr->locate_datum_for_write(*eval_ctx);
      relevance_proj_datum.set_double(relevance);
      relevance_proj_expr->get_evaluated_flags(*eval_ctx).set(count);
      relevance_proj_expr->set_evaluated_projected(*eval_ctx);
      ObDatum *filter_res = nullptr;
      filter_expr->clear_evaluated_flag(*eval_ctx);
      if (OB_FAIL(filter_expr->eval(*eval_ctx, filter_res))) {
      } else {
        need_project = !(filter_res->is_null() || 0 == filter_res->get_int());
      }
    }
  } else if (OB_UNLIKELY(0 != count)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    guard.set_batch_idx(0);
    ObDatum &relevance_proj_datum = relevance_proj_expr->locate_datum_for_write(*eval_ctx);
    relevance_proj_datum.set_double(relevance);
    relevance_proj_expr->set_evaluated_projected(*eval_ctx);
  }
  return ret;
}

int ObSRDaaTIterImpl::cache_result(int64_t &count, const ObDatum &id_datum, const double relevance)
{
  int ret = OB_SUCCESS;
  const common::ObLimitParam *limit_param= iter_param_->limit_param_;
  const int64_t limit = limit_param->limit_;
  const int64_t offset = limit_param->offset_;
  ++input_row_cnt_;
  if (limit_param->is_valid() && input_row_cnt_ <= offset) {
    // TODO: Maybe we should not process offset logic here
    // don't need to project
  } else if (OB_UNLIKELY(count >= buffered_domain_ids_.count() || count >= buffered_relevances_.count())) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    if (OB_FAIL(buffered_domain_ids_.get_data()[count].from_datum(id_datum))) {
      return ret;
    }
    buffered_relevances_.get_data()[count] = relevance;
    ++count;
    ++output_row_cnt_;
    if (limit_param->is_valid() && output_row_cnt_ >= limit) {
      ret = OB_ITER_END;
    }
  }
  return ret;
}

int ObSRDaaTIterImpl::project_results(const int64_t count)
{
  int ret = OB_SUCCESS;
  ObExpr *relevance_proj_expr = iter_param_->relevance_proj_expr_;
  ObExpr *id_proj_expr = iter_param_->id_proj_expr_;
  ObEvalCtx *eval_ctx = iter_param_->eval_ctx_;
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx);

  if (filter_nonzero_score_) {
    // The parent may refer to the same expression. Its next evaluation
    // must use the scores projected in this batch.
    iter_param_->filter_expr_->get_eval_info(*eval_ctx).clear_evaluated_flag();
  }
  if (eval_ctx->is_vectorized()) {
    ObDatum *ids = id_proj_expr->locate_datums_for_update(*eval_ctx, id_proj_expr->is_batch_result() ? count : 1);
    const int64_t id_mask = id_proj_expr->is_batch_result() ? -1 : 0;
    const ObDocIdExt *domain_ids = buffered_domain_ids_.get_data();
    if (set_datum_func_ == ObISparseRetrievalMergeIter::set_datum_int) {
      for (int64_t i = 0; i < count; ++i) {
        set_datum_int(ids[i & id_mask], domain_ids[i]);
      }
    } else {
      for (int64_t i = 0; i < count; ++i) {
        set_datum_shallow(ids[i & id_mask], domain_ids[i]);
      }
    }
    id_proj_expr->get_evaluated_flags(*eval_ctx).set_all(count);
    id_proj_expr->set_evaluated_projected(*eval_ctx);
    if (iter_param_->need_project_relevance()) {
      const bool batch = relevance_proj_expr->is_batch_result();
      ObDatum *scores = relevance_proj_expr->locate_datums_for_update(*eval_ctx, batch ? count : 1);
      for (int64_t i = 0; i < count; ++i) {
        scores[batch ? i : 0].set_double(buffered_relevances_.get_data()[i]);
      }
      relevance_proj_expr->get_evaluated_flags(*eval_ctx).set_all(count);
      relevance_proj_expr->set_evaluated_projected(*eval_ctx);
    }
  } else if (OB_UNLIKELY(1 != count)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    guard.set_batch_idx(0);
    ObDatum &id_proj_datum = id_proj_expr->locate_datum_for_write(*eval_ctx);
    set_datum_func_(id_proj_datum, buffered_domain_ids_[0]);
    id_proj_expr->set_evaluated_projected(*eval_ctx);
    ObDatum &relevance_proj_datum = relevance_proj_expr->locate_datum_for_write(*eval_ctx);
    relevance_proj_datum.set_double(buffered_relevances_[0]);
    relevance_proj_expr->set_evaluated_projected(*eval_ctx);
  }
  return ret;
}

int ObSRDaaTIterImpl::init_merge_heap(const int64_t count)
{
  int ret = OB_SUCCESS;
  ObSRSimpleMerger *simple_merge = nullptr;
  ObSRMergeHeap *loser_tree = nullptr;
  const auto &id_meta = iter_param_->id_proj_expr_->datum_meta_;
  const bool numeric = id_meta.type_ == ObUInt64Type;
  if (numeric || (id_meta.type_ == ObVarcharType && id_meta.cs_type_ == CS_TYPE_BINARY)) {
    if (OB_ISNULL(posting_tree_ = OB_NEWx(PostingMergeTree, iter_allocator_, iter_domain_ids_, numeric))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      merge_heap_ = posting_tree_;
    }
  } else if (count <= ObSRSimpleMerger::USE_SIMPLE_MERGER_MAX_TABLE_CNT) {
    if (OB_ISNULL(simple_merge = OB_NEWx(ObSRSimpleMerger, iter_allocator_, merge_cmp_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      merge_heap_ = simple_merge;
    }
  } else if (OB_ISNULL(loser_tree = OB_NEWx(ObSRLoserTree, iter_allocator_, merge_cmp_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else {
    merge_heap_ = loser_tree;
  }
  if (OB_FAIL(ret)) {
  } else if (OB_FAIL(merge_heap_->init(count, count, *iter_allocator_))) {
  } else if (OB_FAIL(merge_heap_->open(count))) {
  }
  return ret;
}

} // namespace storage
} // namespace oceanbase
