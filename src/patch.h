#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool ywp_patch_init(void);
bool ywp_write_bytes(uint64_t file_off, const void *bytes, size_t len);
bool ywp_apply_named(const char *name, bool enable);
const char * const *ywp_feature_names(int *count);

#ifdef __cplusplus
}
#endif
