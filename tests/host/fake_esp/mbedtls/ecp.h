#ifndef FAKE_ECP_H
#define FAKE_ECP_H

#include <stddef.h>

#define MBEDTLS_ERR_ECP_RANDOM_FAILED -0x4D00
#define MBEDTLS_ECP_DP_SECP256R1 3
#define MBEDTLS_ECP_PF_UNCOMPRESSED 0

typedef struct { int value; } mbedtls_mpi;
typedef struct { int value; } mbedtls_ecp_point;
typedef struct { mbedtls_ecp_point G; } mbedtls_ecp_group;

void mbedtls_ecp_group_init(mbedtls_ecp_group *);
void mbedtls_ecp_group_free(mbedtls_ecp_group *);
void mbedtls_ecp_point_init(mbedtls_ecp_point *);
void mbedtls_ecp_point_free(mbedtls_ecp_point *);
void mbedtls_mpi_init(mbedtls_mpi *);
void mbedtls_mpi_free(mbedtls_mpi *);
int mbedtls_ecp_group_load(mbedtls_ecp_group *, int);
int mbedtls_mpi_read_binary(mbedtls_mpi *, const unsigned char *, size_t);
int mbedtls_mpi_lset(mbedtls_mpi *, int);
int mbedtls_ecp_point_read_binary(const mbedtls_ecp_group *, mbedtls_ecp_point *,
                                  const unsigned char *, size_t);
int mbedtls_ecp_muladd(mbedtls_ecp_group *, mbedtls_ecp_point *, const mbedtls_mpi *,
                       const mbedtls_ecp_point *, const mbedtls_mpi *, const mbedtls_ecp_point *);
int mbedtls_ecp_is_zero(mbedtls_ecp_point *);
int mbedtls_ecp_mul(mbedtls_ecp_group *, mbedtls_ecp_point *, const mbedtls_mpi *,
                    const mbedtls_ecp_point *, int (*)(void *, unsigned char *, size_t), void *);
int mbedtls_ecp_point_write_binary(const mbedtls_ecp_group *, const mbedtls_ecp_point *,
                                   int, size_t *, unsigned char *, size_t);
#endif
