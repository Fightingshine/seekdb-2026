// Host/mock comparison only. Both adaptors use the same candidate C bridge.
int main() {
  constexpr int rows = 320, queries = 4096;
  std::vector<float> vectors(rows * 3, 0);
  std::vector<int64_t> labels(rows);
  for (int row = 0; row < rows; ++row) {
    vectors[row * 3] = static_cast<float>(row);
    labels[row] = -9000000000LL + row * 17;
  }
  int key = 0;
  ob_cuvs_register(&key, vectors.data(), labels.data(), 3, rows);
  const float query[] = {159.25f, 0, 0};
  vsag::Allocator allocator;
  auto start = std::chrono::steady_clock::now();
  for (int trial = 0; trial < queries; ++trial) {
    const float *distances = nullptr; const int64_t *ids = nullptr; int64_t count = 0;
    if (!ob_cuvs_try_search(&key, &allocator, query, 3, 10, distances, ids, count, nullptr, false)
        || count != 10 || ids[0] != labels[159] || distances[0] != 0.0625f) return 2;
    allocator.Deallocate(const_cast<int64_t *>(ids));
    allocator.Deallocate(const_cast<float *>(distances));
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  ob_cuvs_erase(&key);
  if (allocator.live || mock_stats().resources || mock_stats().live_allocations) return 3;
  std::printf("{\"scope\":\"host_mock_adaptor_only\",\"queries\":%d,\"rows\":%d,\"dim\":3,"
              "\"thread_creations_including_build\":%d,\"query_seconds\":%.9f,\"index_builds\":%d,"
              "\"bridge\":\"same_candidate_for_both_adaptors\",\"gpu_execution\":false,\"formal_benchmark\":false}\n",
              queries, rows, adaptor_thread_creations.load(), seconds, mock_stats().builds);
  return 0;
}
