// Included after the production helper functions by the explicit host harness.
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL adaptor line %d: %s\n", __LINE__, #c); std::exit(1); } } while (false)
namespace {
constexpr int rows = 320;
std::vector<float> data() {
  std::vector<float> result(rows * 3, 0);
  for (int row = 0; row < rows; ++row) result[row * 3] = static_cast<float>(row);
  return result;
}
std::vector<int64_t> labels() {
  std::vector<int64_t> result(rows);
  for (int row = 0; row < rows; ++row) result[row] = -9000000000LL + row * 17;
  return result;
}
void check_clean() {
  CHECK(g_ob_cuvs_reg.empty());
  const auto stats = mock_stats();
  CHECK(!stats.resources && !stats.indexes && !stats.index_params && !stats.search_params && !stats.live_allocations && !stats.graph_views);
}
void query_ok(void *key, long k = 10) {
  vsag::Allocator allocator;
  const float query[] = {159.25f, 0, 0};
  const float *distances = nullptr; const int64_t *ids = nullptr; int64_t count = 0;
  CHECK(ob_cuvs_try_search(key, &allocator, query, 3, k, distances, ids, count, nullptr, false));
  CHECK(count == k && ids[0] == labels()[159] && distances[0] == 0.0625f && allocator.live == 2);
  std::set<int64_t> unique(ids, ids + count); CHECK(unique.size() == static_cast<std::size_t>(k));
  allocator.Deallocate(const_cast<int64_t *>(ids)); allocator.Deallocate(const_cast<float *>(distances));
  CHECK(!allocator.live);
}
std::string create_snapshot(void *key) {
  auto vectors = data(); auto ids = labels();
  ob_cuvs_add(key, vectors.data(), ids.data(), 3, rows);
  std::ostringstream stream(std::ios::binary); int rc = 99;
  CHECK(ob_cuvs_serialize(key, stream, rc) && rc == OB_SUCCESS);
  CHECK(mock_stats().builds >= 1);
  const std::string result = stream.str();
  CHECK(result.compare(0, 8, "OBCUVS04") == 0);
  return result;
}
void load_snapshot(void *key, const std::string &snapshot) {
  std::istringstream stream(snapshot, std::ios::binary); char magic[8]; stream.read(magic, 8);
  CHECK(ob_cuvs_deserialize(key, 3, stream, ob_cuvs_snapshot_version(magic)) == OB_SUCCESS);
  CHECK(ob_cuvs_marked(key));
}
void lifecycle() {
  mock_reset(); int key = 0;
  const std::string snapshot = create_snapshot(&key);
  CHECK(mock_stats().builds == 1 && mock_stats().serializes == 0 && mock_stats().graph_copies == 1);
  for (int i = 0; i < 32; ++i) query_ok(&key, i % 2 ? 100 : 10);
  CHECK(adaptor_thread_creations == 1);
  CHECK(g_ob_cuvs_reg[&key]->query_offsets_.capacity() >= 100);
  ob_cuvs_erase(&key); check_clean();
  mock_reset(); load_snapshot(&key, snapshot);
  CHECK(mock_stats().builds == 0 && mock_stats().deserializes == 0 && mock_stats().graph_restores == 1);
  for (int i = 0; i < 16; ++i) query_ok(&key);
  CHECK(mock_stats().builds == 0 && adaptor_thread_creations == 1);
  ob_cuvs_erase(&key); check_clean();
  // A new lifecycle must build its own graph; the worker never reuses one.
  mock_reset(); create_snapshot(&key); CHECK(mock_stats().builds == 1);
  ob_cuvs_erase(&key); check_clean();
}
class ExcludeOne final : public FilterInterface {
public: bool test(int64_t id) override { return id == labels()[159]; }
};
void fallback_and_failures() {
  mock_reset(); int key = 0; create_snapshot(&key);
  const float query[] = {159.25f, 0, 0};
  const float *distances = nullptr; const int64_t *ids = nullptr; int64_t count = 0;
  vsag::Allocator allocator; ExcludeOne exclude;
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, &exclude, false));
  CHECK(!allocator.live && ids == nullptr && distances == nullptr);
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 2, 10, distances, ids, count, nullptr, false));
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, rows + 1, distances, ids, count, nullptr, false));
  allocator.fail_after = 1;
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false));
  CHECK(!allocator.live); allocator.fail_after = -1;
  mock_fail_next(Failure::Search);
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false));
  query_ok(&key);
  // A small streaming delta must not use a stale GPU graph.
  const float added[] = {159.25f, 0, 0}; const int64_t added_id = 123456789;
  const int searches = mock_stats().searches;
  ob_cuvs_add(&key, added, &added_id, 3, 1);
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false));
  CHECK(mock_stats().searches == searches);
  CHECK(!ob_cuvs_vsag_ready(&key));
  ob_cuvs_erase(&key); check_clean();
}
void batches_and_bulk_register() {
  mock_reset(); int key = 0; auto vectors = data(); auto ids = labels();
  ob_cuvs_register(&key, vectors.data(), ids.data(), 3, rows);
  const float queries[] = {159.25f, 0, 0, 159.25f, 0, 0};
  int64_t output[20]; float distances[20]; unsigned offsets[20];
  CHECK(cuvs_knn_search_batch(&key, queries, 2, 10, output, distances) == 2);
  CHECK(output[0] == ids[159] && output[10] == ids[159]);
  CHECK(cuvs_knn_search_batch(&key, queries, INT64_MAX, 10, output, distances) == 0);
  CHECK(cuvs_knn_search_batch(&key, queries, 1, rows + 1, output, distances) == 0);
  CHECK(cuvs_batch_knn(vectors.data(), rows, 3, queries, 2, 10, offsets, distances) == 2);
  CHECK(offsets[0] == 159 && offsets[10] == 159);
  CHECK(cuvs_batch_knn(vectors.data(), rows, 3, queries, INT64_MAX, 10, offsets, distances) == 0);
  CHECK(cuvs_batch_knn(vectors.data(), rows, 3, queries, 1, rows + 1, offsets, distances) == 0);
  ob_cuvs_erase(&key); check_clean();
}
void invalid_results_are_not_published() {
  mock_reset(); int key = 0; create_snapshot(&key);
  const float query[] = {159.25f, 0, 0};
  for (auto failure : {Failure::DuplicateNeighbor, Failure::OutOfRangeNeighbor, Failure::NanDistance}) {
    vsag::Allocator allocator;
    const float *distances = nullptr; const int64_t *ids = nullptr; int64_t count = 0;
    mock_fail_next(failure);
    CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false));
    CHECK(!allocator.live && ids == nullptr && distances == nullptr && count == 0);
    query_ok(&key);
  }
  // Unique GPU offsets can still map to duplicate external IDs.
  auto *entry = g_ob_cuvs_reg[&key];
  entry->ids_[160] = entry->ids_[159];
  vsag::Allocator allocator;
  const float *distances = nullptr; const int64_t *ids = nullptr; int64_t count = 0;
  CHECK(!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false));
  entry->ids_ = entry->buf_ids_;
  query_ok(&key);
  const float queries[] = {159.25f, 0, 0, 159.25f, 0, 0};
  int64_t output[20]; float out_distances[20];
  for (auto failure : {Failure::DuplicateNeighbor, Failure::OutOfRangeNeighbor, Failure::NanDistance}) {
    std::fill(output, output + 20, 12345);
    std::fill(out_distances, out_distances + 20, -9.0f);
    mock_fail_next(failure);
    CHECK(cuvs_knn_search_batch(&key, queries, 2, 10, output, out_distances) == 0);
    for (int i = 0; i < 20; ++i) CHECK(output[i] == 12345 && out_distances[i] == -9.0f);
  }
  ob_cuvs_erase(&key); check_clean();
}
void large_requests_do_not_expand_idle_cache() {
  mock_reset(); int key = 0;
  constexpr int count = 5000;
  std::vector<float> vectors(count * 3, 0);
  std::vector<int64_t> labels(count);
  for (int row = 0; row < count; ++row) { vectors[row * 3] = float(row); labels[row] = 9000000 + row; }
  ob_cuvs_register(&key, vectors.data(), labels.data(), 3, count);
  const float query[] = {159.25f, 0, 0};
  vsag::Allocator allocator;
  for (long k : {4097L, 10L, 4097L}) {
    const float *distances = nullptr; const int64_t *ids = nullptr; int64_t returned = 0;
    CHECK(ob_cuvs_try_search(&key, &allocator, query, 3, k, distances, ids, returned, nullptr, false));
    CHECK(returned == k && ids[0] == labels[159]);
    allocator.Deallocate(const_cast<int64_t *>(ids)); allocator.Deallocate(const_cast<float *>(distances));
    auto *entry = g_ob_cuvs_reg[&key];
    CHECK(entry->query_offsets_.capacity() < 4097 && entry->query_distances_.capacity() < 4097
          && entry->checked_ids_.capacity() < 4097);
  }
  CHECK(!allocator.live); ob_cuvs_erase(&key); check_clean();
}
void malformed_snapshots() {
  mock_reset(); int key = 0;
  std::string snapshot = create_snapshot(&key); ob_cuvs_erase(&key); check_clean();
  for (std::size_t cut : {std::size_t(8), std::size_t(15), std::size_t(31), snapshot.size() - 1}) {
    std::istringstream stream(snapshot.substr(8, cut - 8), std::ios::binary);
    CHECK(ob_cuvs_deserialize(&key, 3, stream, 4) != OB_SUCCESS); check_clean();
  }
  std::istringstream wrong_dim(snapshot.substr(8), std::ios::binary);
  CHECK(ob_cuvs_deserialize(&key, 4, wrong_dim, 4) != OB_SUCCESS); check_clean();
  for (int field : {8, 16, 20, 24, 32 + rows * (8 + 3 * 2)}) {
    std::string corrupt = snapshot;
    const uint32_t bad = UINT32_MAX;
    std::memcpy(&corrupt[field], &bad, sizeof(bad));
    std::istringstream stream(corrupt.substr(8), std::ios::binary);
    CHECK(ob_cuvs_deserialize(&key, 3, stream, 4) != OB_SUCCESS); check_clean();
  }
}
void compact_and_legacy_snapshots() {
  mock_reset(); int key = 0;
  auto vectors = data(); auto ids = labels();
  ob_cuvs_register(&key, vectors.data(), ids.data(), 3, rows);
  // Construct the original OBCUVS02 wrapper using its unchanged bridge API.
  ObCuvsSnapshotFile file;
  ObCuvsSnapshotJob job{file.path_, g_ob_cuvs_reg[&key]->bridge_.get(), rows, 3, false, -1};
  CHECK(ob_cuvs_snapshot_big_stack(job));
  CHECK(fseeko(file.file_, 0, SEEK_END) == 0);
  const uint64_t bytes = static_cast<uint64_t>(ftello(file.file_)); rewind(file.file_);
  std::vector<char> payload(bytes); CHECK(fread(payload.data(), 1, bytes, file.file_) == bytes);
  std::ostringstream old(std::ios::binary);
  const int32_t dim = 3, reserved = 0; const int64_t n = rows;
  CHECK(ob_cuvs_write(old, OB_CUVS_SNAPSHOT_MAGIC, 8) && ob_cuvs_write(old, &bytes, 8)
        && ob_cuvs_write(old, &dim, 4) && ob_cuvs_write(old, &reserved, 4)
        && ob_cuvs_write(old, &n, 8) && ob_cuvs_write(old, ids.data(), ids.size() * 8)
        && ob_cuvs_write(old, vectors.data(), vectors.size() * 4)
        && ob_cuvs_write(old, payload.data(), payload.size()));
  ob_cuvs_erase(&key); check_clean();
  mock_reset(); load_snapshot(&key, old.str()); query_ok(&key);
  CHECK(mock_stats().builds == 0 && mock_stats().deserializes == 1);
  std::ostringstream compact(std::ios::binary); int rc = 99;
  CHECK(ob_cuvs_serialize(&key, compact, rc) && rc == OB_SUCCESS);
  const auto snapshot = compact.str();
  CHECK(snapshot.size() == 32 + rows * (8 + 3 * 2 + 128 * 4));
  CHECK(snapshot.compare(0, 8, "OBCUVS04") == 0);
  ob_cuvs_erase(&key); check_clean();
  mock_reset(); load_snapshot(&key, snapshot); query_ok(&key);
  std::ostringstream roundtrip(std::ios::binary);
  CHECK(ob_cuvs_serialize(&key, roundtrip, rc) && rc == OB_SUCCESS && roundtrip.str() == snapshot);
  CHECK(mock_stats().builds == 0 && mock_stats().graph_restores == 1 && !mock_stats().serializes);
  for (auto failure : {Failure::GetGraph, Failure::GraphViewAfterCreate}) {
    mock_fail_next(failure); std::ostringstream failed;
    CHECK(ob_cuvs_serialize(&key, failed, rc) && rc != OB_SUCCESS && !mock_stats().graph_views);
  }
  mock_fail_copy(1); std::ostringstream failed;
  CHECK(ob_cuvs_serialize(&key, failed, rc) && rc != OB_SUCCESS && !mock_stats().graph_views);
  std::ostream bad_stream(nullptr);
  CHECK(ob_cuvs_serialize(&key, bad_stream, rc) && rc != OB_SUCCESS);
  ob_cuvs_erase(&key); check_clean();
}
void multi_chunk_snapshot() {
  mock_reset(); int key = 0; constexpr int n = 8500, dim = 3;
  std::vector<float> vectors(n * dim, 0); std::vector<int64_t> ids(n);
  for (int row = 0; row < n; ++row) { vectors[row * dim] = float(row); ids[row] = -3LL * row - 999; }
  ob_cuvs_add(&key, vectors.data(), ids.data(), dim, n);
  std::ostringstream out(std::ios::binary); int rc = 99;
  CHECK(ob_cuvs_serialize(&key, out, rc) && rc == OB_SUCCESS);
  CHECK(mock_stats().builds == 1 && mock_stats().graph_copies == 2
        && mock_stats().graph_copy_bytes == n * 128 * 4 && !mock_stats().serializes);
  const auto snapshot = out.str(); ob_cuvs_erase(&key); check_clean(); mock_reset();
  load_snapshot(&key, snapshot);
  CHECK(g_ob_cuvs_reg[&key]->buf_ids_ == ids && g_ob_cuvs_reg[&key]->buf_vecs_ == vectors);
  std::ostringstream restored(std::ios::binary);
  CHECK(ob_cuvs_serialize(&key, restored, rc) && rc == OB_SUCCESS && restored.str() == snapshot);
  CHECK(!mock_stats().builds && mock_stats().graph_restores == 1);
  ob_cuvs_erase(&key); check_clean();
}
void lossless_snapshot_values() {
  // Finite FP16-range values can round or underflow. Restore the original FP32
  // bytes rather than accepting a merely finite approximation after restart.
  for (const float value : {0.1f, 1.0001f, 1.0e-8f, 70000.0f, -90000.0f,
                            65504.0f, 0x1p-24f, -0.0f}) {
    mock_reset(); int key = 0;
    auto vectors = data(); auto ids = labels();
    vectors[1] = value;
    ob_cuvs_add(&key, vectors.data(), ids.data(), 3, rows);
    std::ostringstream out(std::ios::binary); int rc = 99;
    CHECK(ob_cuvs_serialize(&key, out, rc) && rc == OB_SUCCESS);
    const auto snapshot = out.str();
    const bool exact_half = value == 65504.0f || value == 0x1p-24f || value == 0.0f;
    CHECK(snapshot.compare(0, 8, exact_half ? "OBCUVS04" : "OBCUVS03") == 0);
    ob_cuvs_erase(&key); check_clean(); mock_reset();
    load_snapshot(&key, snapshot);
    const auto &restored = g_ob_cuvs_reg[&key]->buf_vecs_;
    CHECK(restored.size() == vectors.size());
    CHECK(std::memcmp(restored.data(), vectors.data(), vectors.size() * sizeof(float)) == 0);
    CHECK(mock_stats().builds == 0 && mock_stats().graph_restores == 1);
    ob_cuvs_erase(&key); check_clean();
  }
}
void fresh_process_reload(const char *program) {
  mock_reset(); int key = 0;
  std::string snapshot = create_snapshot(&key); ob_cuvs_erase(&key); check_clean();
  char path[] = "/tmp/cuvs-adaptor-host-XXXXXX"; int fd = mkstemp(path); CHECK(fd >= 0);
  CHECK(write(fd, snapshot.data(), snapshot.size()) == static_cast<ssize_t>(snapshot.size())); close(fd);
  pid_t child = fork(); CHECK(child >= 0);
  if (child == 0) { execl(program, program, "--reload-file", path, static_cast<char *>(nullptr)); _exit(8); }
  int status = 0; CHECK(waitpid(child, &status, 0) == child);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0); CHECK(unlink(path) == 0);
}
}
int main(int argc, char **argv) {
  if (argc == 2 && std::strcmp(argv[1], "--cpu-only") == 0) {
    CHECK(!ob_cuvs_enabled() && !ob_cuvs_marked(nullptr));
    auto job = [](void *arg) -> void * { ++*static_cast<int *>(arg); return nullptr; };
    int called = 0;
    CHECK(!ob_cuvs_run_job(job, &called));
    CHECK(called == 0 && adaptor_thread_creations == 0);
    CHECK(cuvs_batch_knn(nullptr, 0, 0, nullptr, 0, 0, nullptr, nullptr) == 0);
    check_clean(); std::puts("PASS CPU-disabled adaptor starts no GPU worker"); return 0;
  }
  if (argc == 3 && std::strcmp(argv[1], "--reload-file") == 0) {
    std::ifstream file(argv[2], std::ios::binary);
    std::string snapshot((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    int key = 0; load_snapshot(&key, snapshot); query_ok(&key);
    CHECK(mock_stats().builds == 0); ob_cuvs_erase(&key); check_clean(); return 0;
  }
  CHECK(ob_cuvs_enabled());
  lifecycle(); std::puts("PASS adaptor_snapshot_search_lifecycle");
  fallback_and_failures(); std::puts("PASS adaptor_filter_stale_and_failure_paths");
  batches_and_bulk_register(); std::puts("PASS adaptor_batch_and_bulk_paths");
  invalid_results_are_not_published(); std::puts("PASS adaptor_result_integrity");
  large_requests_do_not_expand_idle_cache(); std::puts("PASS adaptor_large_request_cache_bound");
  malformed_snapshots(); std::puts("PASS adaptor_malformed_snapshots");
  compact_and_legacy_snapshots(); std::puts("PASS adaptor_compact_and_legacy_snapshots");
  multi_chunk_snapshot(); std::puts("PASS adaptor_multi_chunk_snapshot");
  lossless_snapshot_values(); std::puts("PASS adaptor_lossless_snapshot_values");
  fresh_process_reload(argv[0]); std::puts("PASS adaptor_fresh_process_reload");
  std::puts("Actual adaptor helper bodies + fake external APIs; no seekdb/SQL/GPU validation.");
}
