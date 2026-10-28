#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { cudaSuccess = 0, cudaErrorUnknown = 1 } cudaError_t;
typedef enum { cudaMemcpyDefault = 4 } cudaMemcpyKind;
typedef void* cudaStream_t;
cudaError_t cudaMemcpy(void* destination, const void* source, size_t bytes,
                       cudaMemcpyKind kind);
#ifdef __cplusplus
}
#endif
