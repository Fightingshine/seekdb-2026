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
#include "query/das/ob_das_iter_access.h"
#include "sql/das/iter/ob_das_scan_iter.h"
#include "share/rc/ob_server_runtime.h"
#include "data_plane/access/ob_tablet_scan.h"
#include "src/sql/engine/ob_exec_context.h"
#include "sql/engine/basic/ob_chunk_datum_store.h"
#include "sql/engine/ob_physical_plan.h"
#include "sql/engine/ob_physical_plan_ctx.h"
#include "sql/engine/expr/ob_expr_operator.h"
#include "sql/das/ob_das_scan_op.h"
#include "data_plane/access/ob_table_read_info.h"

namespace oceanbase
{
using namespace common;
namespace sql
{

// Match predicates structurally and compare bound values byte for byte. A slot is
// private to the local execution, so plan cache reuse cannot retain row payloads.
class SharedFilterRows : public ObExprOperatorCtx
{
public:
  using Row = ObChunkDatumStore::StoredRow;
  static constexpr int64_t MAX_ROWS = 2048;
  static constexpr int64_t MAX_BYTES = 2 * 1024 * 1024;
  static constexpr int64_t MAX_COLUMNS = 32;
  static constexpr int64_t KEY_BYTES = 4096;
  struct Signature {
    char bytes_[KEY_BYTES];
    int64_t size_ = 0;
    bool put(const void *data, int64_t size)
    {
      bool ok = size >= 0 && size <= KEY_BYTES - size_;
      if (ok && size > 0) {
        MEMCPY(bytes_ + size_, data, size);
        size_ += size;
      }
      return ok;
    }
    template <typename T> bool put(const T &value) { return put(&value, sizeof(value)); }
    template <typename T> bool encode(const T &value)
    {
      return OB_SUCCESS == value.serialize(bytes_, KEY_BYTES, size_);
    }
  };
  ObArenaAllocator payload_{"SharedScanRows"};
  Signature signature_;
  const ObDASScanCtDef *producer_ = nullptr;
  Row **rows_ = nullptr;
  int64_t count_ = 0;
  int64_t used_ = 0;
  bool complete_ = false;

  static uint64_t column_id(const ObExpr *expr, const ObDASScanCtDef &def)
  {
    for (int64_t i = 0; i < def.pd_expr_spec_.access_exprs_.count(); ++i) {
      if (def.pd_expr_spec_.access_exprs_.at(i) == expr) {
        return def.access_column_ids_.at(i);
      }
    }
    return OB_INVALID_ID;
  }

  static bool encode_expr(const ObExpr &expr, const ObDASScanCtDef &def,
                          ObEvalCtx &ctx, Signature &sig, int depth)
  {
    if (depth > 20 || !sig.put(expr.type_) || !sig.put(expr.datum_meta_.type_)
        || !sig.put(expr.datum_meta_.cs_type_) || !sig.put(expr.datum_meta_.scale_) || !sig.put(expr.datum_meta_.precision_)
        || !sig.put(expr.obj_meta_) || !sig.put(expr.arg_cnt_)) {
      return false;
    }
    if (expr.type_ == T_REF_COLUMN) {
      const uint64_t cid = column_id(&expr, def);
      return cid != OB_INVALID_ID && sig.put(cid);
    } else if (expr.arg_cnt_ == 0) {
      // Only SQL literals and parameter frames. Functions with zero arguments
      // may consult time, session variables or other mutable state.
      if ((!IS_CONST_LITERAL(expr.type_) && expr.type_ != T_QUESTIONMARK)
          || is_lob_storage(expr.datum_meta_.type_) || expr.datum_meta_.type_ == ObExtendType) {
        return false;
      }
      ObDatum *value = nullptr;
      if (OB_SUCCESS != expr.eval(ctx, value) || value == nullptr) {
        return false;
      }
      const int64_t len = value->is_null() ? -1 : value->len_;
      return sig.put(len) && (len < 0 || sig.put(value->ptr_, len));
    }
    switch (expr.type_) {
      case T_OP_EQ: case T_OP_LE: case T_OP_LT: case T_OP_GE: case T_OP_GT:
      case T_OP_BOOL: case T_OP_AND: case T_OP_OR: case T_OP_IS: case T_OP_IS_NOT:
      case T_FUN_SYS_JSON_CONTAINS:
      case T_FUN_SYS_CAST:
        break;
      default:
        return false;
    }
    if (!sig.put(expr.eval_func_) || !sig.put(expr.extra_)
        || !sig.put(expr.inner_func_cnt_)
        || !sig.put(expr.inner_functions_, sizeof(void *) * expr.inner_func_cnt_)) {
      return false;
    }
    for (int64_t i = 0; i < expr.arg_cnt_; ++i) {
      if (!encode_expr(*expr.args_[i], def, ctx, sig, depth + 1)) {
        return false;
      }
    }
    return true;
  }

  // A single-key-prefix equality may be present both in the range and in the
  // scan filters. Elide it from the signature only after proving the exact
  // signed integer value against both endpoints of the same leading PK column.
  static bool covered_by_range(const ObExpr &expr, const ObDASScanCtDef &def,
                               const ObNewRange &range, ObEvalCtx &ctx)
  {
    if (expr.type_ != T_OP_EQ || expr.arg_cnt_ != 2 || expr.args_[0]->type_ != T_REF_COLUMN
        || !ob_is_int_tc(expr.args_[0]->datum_meta_.type_)
        || (expr.args_[1]->type_ != T_QUESTIONMARK && !IS_CONST_LITERAL(expr.args_[1]->type_))
        || !ob_is_int_tc(expr.args_[1]->datum_meta_.type_)) {
      return false;
    }
    const auto &read_info = def.table_param_.get_read_info();
    if (read_info.get_schema_rowkey_count() == 0 || read_info.get_columns_desc().empty()
        || read_info.get_columns_desc().at(0).col_id_ != column_id(expr.args_[0], def)
        || range.start_key_.get_obj_cnt() == 0 || range.end_key_.get_obj_cnt() == 0) {
      return false;
    }
    const ObObj &lo = range.start_key_.get_obj_ptr()[0];
    const ObObj &hi = range.end_key_.get_obj_ptr()[0];
    ObDatum *d = nullptr;
    return ob_is_int_tc(lo.get_type()) && ob_is_int_tc(hi.get_type())
        && lo.get_int() == hi.get_int() && OB_SUCCESS == expr.args_[1]->eval(ctx, d)
        && d != nullptr && !d->is_null() && d->get_int() == lo.get_int();
  }

  static bool describe(const storage::ObTableScanParam &param, const ObDASScanCtDef &def,
                       ObEvalCtx &ctx, Signature &key, ObIArray<ObExpr *> &common, ObExpr *&required)
  {
    if (param.key_ranges_.count() != 1 || param.key_ranges_.at(0).is_single_rowkey()
        || !param.range_array_pos_.empty() || !param.mbr_filters_.empty()
        || !param.sample_info_.is_no_sample() || param.for_update_ || param.is_get_
        || param.is_mds_query_ || param.scan_flag_.is_reverse_scan()
        || param.limit_param_.limit_ >= 0 || !param.snapshot_.is_valid()
        || param.op_filters_ == nullptr || param.op_filters_->empty()
        || def.result_output_.count() > MAX_COLUMNS || def.result_output_.empty()
        || !def.aggregate_column_ids_.empty() || !def.group_by_column_ids_.empty()) {
      return false;
    }
    if (!key.put(def.ref_table_id_) || !key.put(param.schema_version_) || !key.put(param.tablet_id_.id())
        || !key.encode(param.snapshot_) || !key.encode(param.tx_id_) || !key.put(param.tx_seq_base_)
        || !key.encode(param.key_ranges_.at(0)) || !key.put(param.fb_snapshot_.get_val_for_tx(true))) {
      return false;
    }
    Signature expressions;
    ObSEArray<ObString, 8> parts;
    for (int64_t i = 0; i < param.op_filters_->count(); ++i) {
      ObExpr *expr = param.op_filters_->at(i);
      if (expr->type_ == T_OP_IS_NOT && expr->arg_cnt_ == 2 && expr->args_[1]->datum_meta_.type_ == ObNullType
          && expr->args_[0]->type_ == T_REF_COLUMN && expr->args_[0]->obj_meta_.is_collection_sql_type()) {
        if (required != nullptr) { return false; }
        required = expr->args_[0];
      } else if (OB_SUCCESS != common.push_back(expr)) {
        return false;
      } else if (!covered_by_range(*expr, def, param.key_ranges_.at(0), ctx)) {
        const int64_t start = expressions.size_;
        if (!encode_expr(*expr, def, ctx, expressions, 0)
            || OB_SUCCESS != parts.push_back(ObString(expressions.size_ - start, expressions.bytes_ + start))) {
          return false;
        }
      }
    }
    std::sort(parts.begin(), parts.end(), [](const ObString &a, const ObString &b) { return a.compare(b) < 0; });
    for (int64_t i = 0; i < parts.count(); ++i) {
      if (!key.put(parts.at(i).length()) || !key.put(parts.at(i).ptr(), parts.at(i).length())) { return false; }
    }
    return !common.empty();
  }
};

int ObDASScanIter::bind_shared_rows()
{
  int ret = OB_SUCCESS;
  shared_rows_ = nullptr;
  shared_pos_ = 0;
  shared_not_null_ = -1;
  if (scan_ctdef_->shared_filter_slot_ == 0 || exec_ctx_ == nullptr || eval_ctx_ == nullptr
      || exec_ctx_->get_physical_plan_ctx() == nullptr) {
    return ret;
  }
  const auto *plan = exec_ctx_->get_physical_plan_ctx()->get_phy_plan();
  if (plan == nullptr || !plan->is_local_plan() || !plan->is_plain_select()) {
    return ret;
  }
  const uint32_t slot = scan_ctdef_->shared_filter_slot_ - 1;
  if (slot >= exec_ctx_->get_expr_op_size()) {
    return ret;
  }
  SharedFilterRows::Signature key;
  ObSEArray<ObExpr *, 8> common;
  ObExpr *required = nullptr;
  if (!SharedFilterRows::describe(*scan_param_, *scan_ctdef_, *eval_ctx_, key, common, required)) {
    return ret;
  }
  auto *cache = static_cast<SharedFilterRows *>(exec_ctx_->get_expr_op_ctx(slot));
  if (cache == nullptr) {
    if (OB_FAIL(exec_ctx_->create_expr_op_ctx(slot, cache))) {
      return ret;
    }
    cache->producer_ = scan_ctdef_;
    cache->signature_ = key;
    if (OB_ISNULL(cache->rows_ = static_cast<SharedFilterRows::Row **>(cache->payload_.alloc(
        sizeof(SharedFilterRows::Row *) * SharedFilterRows::MAX_ROWS)))) {
      return OB_ALLOCATE_MEMORY_FAILED;
    }
    // A separate cursor leaves the normal path at its starting position if
    // materialization reaches its cap. Only the modality-specific NULL test is
    // postponed; storage still evaluates every common data-table predicate.
    auto &param = *scan_param_;
    auto *filters = param.op_filters_;
    auto *storage_filter = param.pd_storage_filters_;
    const int32_t flags = param.pd_storage_flag_;
    ObStoragePushdownFlag pd(flags);
    pd.set_filter_pushdown(false);
    pd.set_enable_skip_index(false);
    param.op_filters_ = &common;
    param.pd_storage_filters_ = nullptr;
    param.pd_storage_flag_ = pd.pd_flag_;
    ObNewRowIterator *cursor = nullptr;
    bool end = false;
    if (OB_FAIL(tsc_service_->table_scan(param, cursor))) {
    } else {
      ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx_);
      while (OB_SUCC(ret) && !end && cache->used_ <= SharedFilterRows::MAX_BYTES
             && cache->count_ <= SharedFilterRows::MAX_ROWS) {
        int64_t n = 0;
        clear_evaluated_flag();
        if (eval_ctx_->max_batch_size_ > 0) {
          ret = cursor->get_next_rows(n, eval_ctx_->max_batch_size_);
        } else {
          ret = cursor->get_next_row();
          n = OB_SUCCESS == ret ? 1 : 0;
        }
        if (ret == OB_ITER_END) {
          ret = OB_SUCCESS;
          end = true;
        }
        guard.set_batch_size(n);
        for (int64_t i = 0; OB_SUCC(ret) && i < n; ++i) {
          guard.set_batch_idx(i);
          int64_t bytes = 0;
          char *buf = nullptr;
          if (cache->count_ == SharedFilterRows::MAX_ROWS) {
            ++cache->count_;
            break;
          } else if (OB_FAIL(ObChunkDatumStore::Block::row_store_size(*output_, *eval_ctx_, bytes))) {
          } else if ((cache->used_ += bytes) > SharedFilterRows::MAX_BYTES) {
            break;
          } else if (OB_ISNULL(buf = static_cast<char *>(cache->payload_.alloc(bytes)))) {
            ret = OB_ALLOCATE_MEMORY_FAILED;
          } else if (OB_FAIL(SharedFilterRows::Row::build(cache->rows_[cache->count_], *output_, *eval_ctx_, buf, bytes))) {
          } else {
            ++cache->count_;
          }
        }
      }
      cache->complete_ = OB_SUCC(ret) && end && cache->count_ <= SharedFilterRows::MAX_ROWS
                         && cache->used_ <= SharedFilterRows::MAX_BYTES;
      const int tmp_ret = tsc_service_->revert_scan_iter(cursor);
      if (OB_SUCC(ret)) { ret = tmp_ret; }
    }
    param.op_filters_ = filters;
    param.pd_storage_filters_ = storage_filter;
    param.pd_storage_flag_ = flags;
    if (!cache->complete_) { cache->payload_.reset(); }
    clear_evaluated_flag();
    LOG_DEBUG("shared filter projection populated", K(cache->complete_), K(cache->count_), K(cache->used_));
  }
  if (OB_FAIL(ret) || !cache->complete_ || key.size_ != cache->signature_.size_
      || MEMCMP(key.bytes_, cache->signature_.bytes_, key.size_) != 0) {
    return ret;
  }
  const uint64_t required_id = required == nullptr ? OB_INVALID_ID : SharedFilterRows::column_id(required, *scan_ctdef_);
  for (int64_t i = 0; i < output_->count(); ++i) {
    const uint64_t id = SharedFilterRows::column_id(output_->at(i), *scan_ctdef_);
    int64_t j = 0;
    for (; j < cache->producer_->result_output_.count(); ++j) {
      auto *src = cache->producer_->result_output_.at(j);
      if (id != OB_INVALID_ID && id == SharedFilterRows::column_id(src, *cache->producer_)
          && src->obj_meta_ == output_->at(i)->obj_meta_) {
        break;
      }
    }
    if (j == cache->producer_->result_output_.count()) { return ret; }
    shared_map_[i] = j;
    if (id == required_id) { shared_not_null_ = j; }
  }
  if (required == nullptr || shared_not_null_ >= 0) {
    shared_rows_ = cache;
    LOG_DEBUG("shared filter projection bound", K(cache->count_), K(shared_not_null_));
  }
  return ret;
}

int ObDASScanIter::read_shared_rows(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  count = 0;
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx_);
  guard.set_batch_size(capacity);
  while (shared_pos_ < shared_rows_->count_ && count < capacity) {
    const auto &row = *shared_rows_->rows_[shared_pos_++];
    if (shared_not_null_ >= 0 && row.cells()[shared_not_null_].is_null()) { continue; }
    guard.set_batch_idx(count++);
    for (int64_t j = 0; j < output_->count(); ++j) {
      auto &expr = *output_->at(j);
      expr.locate_expr_datum(*eval_ctx_) = row.cells()[shared_map_[j]];
      expr.set_evaluated_projected(*eval_ctx_);
    }
  }
  return count == 0 ? OB_ITER_END : ret;
}

int ObDASScanIter::inner_init(ObDASIterParam &param)
{
  int ret = OB_SUCCESS;
  if (param.type_ != ObDASIterType::DAS_ITER_SCAN) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    const ObDASScanCtDef *scan_ctdef = (static_cast<ObDASScanIterParam&>(param)).scan_ctdef_;
    scan_ctdef_ = scan_ctdef;
    output_ = &scan_ctdef->result_output_;
    tsc_service_ = is_virtual_table(scan_ctdef->ref_table_id_)
                       ? share::server_service<common::ObIVirtualTableScan>()
                       : share::server_service<common::ObITabletScan>();
    if (OB_ISNULL(tsc_service_)) {
      ret = OB_NOT_INIT;
    }
  }

  return ret;
}

int ObDASScanIter::inner_reuse()
{
  shared_rows_ = nullptr;
  int ret = OB_SUCCESS;
  // NOTE: need_switch_param_ should have been set before call reuse().
  if (OB_ISNULL(scan_param_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(tsc_service_->reuse_scan_iter(scan_param_->need_switch_param_, result_))) {
  } else {
    scan_param_->key_ranges_.reuse();
    scan_param_->mbr_filters_.reuse();
  }
  return ret;
}

int ObDASScanIter::inner_release()
{
  shared_rows_ = nullptr;
  int ret = OB_SUCCESS;
  if (OB_NOT_NULL(result_)) {
    if (OB_FAIL(tsc_service_->revert_scan_iter(result_))) {
    }
    result_ = nullptr;
  }
  return ret;
}

int ObDASScanIter::do_table_scan()
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(scan_param_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_UNLIKELY(nullptr != result_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(tsc_service_->table_scan(*scan_param_, result_))) {
    if (OB_SNAPSHOT_DISCARDED == ret && scan_param_->fb_snapshot_.is_valid()) {
      ret = OB_INVALID_QUERY_TIMESTAMP;
    } else if (OB_TRY_LOCK_ROW_CONFLICT != ret) {
    }
  }

  if (OB_SUCC(ret) && scan_ctdef_->shared_filter_slot_ != 0) {
    ret = bind_shared_rows();
  }
  return ret;
}

// Reset the storage iterator without discarding the caller's scan ranges.
int ObDASScanIter::reuse_result_for_rescan()
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(tsc_service_) || OB_ISNULL(scan_param_) || OB_ISNULL(result_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(tsc_service_->reuse_scan_iter(scan_param_->need_switch_param_, result_))) {
  }
  return ret;
}

int ObDASScanIter::rescan()
{
  shared_rows_ = nullptr;
  int ret = OB_SUCCESS;
  if (OB_ISNULL(scan_param_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(tsc_service_->table_rescan(*scan_param_, result_))) {
      if (OB_SNAPSHOT_DISCARDED == ret && scan_param_->fb_snapshot_.is_valid()) {
        ret = OB_INVALID_QUERY_TIMESTAMP;
      }
  } else {
    // reset need_switch_param_ after real rescan.
    scan_param_->need_switch_param_ = false;
  }

  return ret;
}

int ObDASScanIter::advance_scan()
{
  shared_rows_ = nullptr;
  int ret = OB_SUCCESS;
  if (OB_ISNULL(scan_param_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(tsc_service_->table_advance_scan(*scan_param_, result_))) {
  }
  return ret;
}

int ObDASScanIter::inner_get_next_row()
{
  if (shared_rows_ != nullptr) {
    int64_t count = 0;
    return read_shared_rows(count, 1);
  }
  int ret = OB_SUCCESS;

  if (OB_ISNULL(result_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(result_->get_next_row())) {
    if (ret != OB_ITER_END) {
    }
  }
  return ret;
}

int ObDASScanIter::inner_get_next_rows(int64_t &count, int64_t capacity)
{
  if (shared_rows_ != nullptr) { return read_shared_rows(count, capacity); }
  int ret = OB_SUCCESS;

  if (OB_ISNULL(result_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(result_->get_next_rows(count, capacity))) {
    if (ret != OB_ITER_END) {
    }
  }
  const ObBitVector *skip = nullptr;
  PRINT_VECTORIZED_ROWS(SQL, DEBUG, *eval_ctx_, *output_, count, skip);
  return ret;
}

void ObDASScanIter::clear_evaluated_flag()
{
  OB_ASSERT(nullptr != scan_param_);
  if (OB_NOT_NULL(scan_param_->op_)) {
    scan_param_->op_->clear_evaluated_flag();
  }
}

int ObDASScanIter::set_scan_rowkey(ObEvalCtx *eval_ctx,
                                   const ObIArray<ObExpr *> &rowkey_exprs,
                                   const ObDASScanCtDef *lookup_ctdef,
                                   ObIAllocator *alloc,
                                   int64_t group_id)
{
  int ret = OB_SUCCESS;
  ObNewRange range;
  if (OB_ISNULL(eval_ctx) || OB_UNLIKELY(rowkey_exprs.empty()) || OB_ISNULL(lookup_ctdef) || OB_ISNULL(alloc)) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    ObObj *obj_ptr = nullptr;
    void *buf = nullptr;
    int64_t rowkey_cnt = rowkey_exprs.count();
    if (OB_ISNULL(buf = alloc->alloc(sizeof(ObObj) * rowkey_cnt))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      obj_ptr = new (buf) ObObj(rowkey_cnt);
    }

    for (int64_t i = 0; OB_SUCC(ret) && i < rowkey_cnt; i++) {
      ObObj tmp_obj;
      const ObExpr *expr = rowkey_exprs.at(i);
      ObDatum &col_datum = expr->locate_expr_datum(*eval_ctx);
      if (OB_UNLIKELY(T_PSEUDO_GROUP_ID == expr->type_ || T_PSEUDO_ROW_TRANS_INFO_COLUMN == expr->type_)) {
        // skip.
      } else if (OB_FAIL(col_datum.to_obj(tmp_obj, expr->obj_meta_, expr->obj_datum_map_))) {
      } else if (OB_FAIL(ob_write_obj(*alloc, tmp_obj, obj_ptr[i]))) {
      }
    }

    if (OB_SUCC(ret)) {
      ObRowkey row_key(obj_ptr, rowkey_cnt);
      if (OB_FAIL(range.build_range(lookup_ctdef->ref_table_id_, row_key))) {
      } else if (FALSE_IT(range.group_idx_ = ObNewRange::get_group_idx(group_id))) {
      } else if (OB_FAIL(scan_param_->key_ranges_.push_back(range))) {
      } else {
        scan_param_->is_get_ = true;
      }
    }
  }

  return ret;
}

}  // namespace sql

namespace query
{

int das_scan_next_row(sql::ObDASScanIter *iterator)
{
  return OB_ISNULL(iterator) ? common::OB_INVALID_ARGUMENT
                             : iterator->get_next_row();
}

int das_scan_next_rows(
    sql::ObDASScanIter *iterator, int64_t &count, const int64_t capacity)
{
  return OB_ISNULL(iterator) ? common::OB_INVALID_ARGUMENT
                             : iterator->get_next_rows(count, capacity);
}

int das_scan_reuse(sql::ObDASScanIter *iterator)
{
  return OB_ISNULL(iterator) ? common::OB_INVALID_ARGUMENT : iterator->reuse();
}

int das_scan_rescan(sql::ObDASScanIter *iterator)
{
  return OB_ISNULL(iterator) ? common::OB_INVALID_ARGUMENT : iterator->rescan();
}

int das_scan_advance(sql::ObDASScanIter *iterator)
{
  return OB_ISNULL(iterator) ? common::OB_INVALID_ARGUMENT
                             : iterator->advance_scan();
}

void das_scan_reset(sql::ObDASScanIter *iterator)
{
  if (OB_NOT_NULL(iterator)) {
    iterator->reset();
  }
}

void das_scan_set_param(
    sql::ObDASScanIter *iterator, storage::ObTableScanParam &scan_param)
{
  if (OB_NOT_NULL(iterator)) {
    iterator->set_scan_param(scan_param);
  }
}

} // namespace query
}  // namespace oceanbase
