#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

bool ywp_patch_init(void);
/* returns true only if bytes verified after write */
bool ywp_write_bytes(uint64_t file_off, const void *bytes, size_t len);
bool ywp_apply_named(const char *name, bool enable);
/* debug: last error message */
const char *ywp_last_error(void);

#ifdef __cplusplus
}
#endif
