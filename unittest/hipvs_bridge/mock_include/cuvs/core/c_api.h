#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uintptr_t cuvsResources_t;
typedef enum { CUVS_SUCCESS = 0, CUVS_ERROR = 1 } cuvsError_t;
cuvsError_t cuvsResourcesCreate(cuvsResources_t* resources);
cuvsError_t cuvsResourcesDestroy(cuvsResources_t resources);
cuvsError_t cuvsRMMAlloc(cuvsResources_t resources, void** pointer, size_t bytes);
cuvsError_t cuvsRMMFree(cuvsResources_t resources, void* pointer, size_t bytes);
const char* cuvsGetLastErrorText(void);
#ifdef __cplusplus
}
#endif
