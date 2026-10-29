/* TEST FIXTURE ONLY: a separate OpenMP runtime, never the real SDK. */
namespace { thread_local int runtime_threads = 128; }
extern "C" {
int omp_get_max_threads(void) { return runtime_threads; }
void omp_set_num_threads(int value) { runtime_threads = value; }
int fixture_omp_threads(void) { return runtime_threads; }
}
