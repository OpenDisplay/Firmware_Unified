/* sha256.h -- host stand-in for the SDK's SHA-256, for a suite that compares no digest. */
#ifndef OD_TEST_FAKE_OM66_SHA256_H
#define OD_TEST_FAKE_OM66_SHA256_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint32_t unused; } SHA256_CTX;
#define sha256_init(ctx) ((void)(ctx))
#define sha256_update(ctx, data, len) ((void)(ctx), (void)(data), (void)(len))
#define sha256_final(ctx, out) ((void)(ctx), memset((out), 0, 32u))

#endif
