/* RFC 9382 Appendix B, display role B. Public test scalars only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bearssl.h"

#include "od_hal_crypto.h"
#include "od_spake2.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "RFC 9382 check failed at line %d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

static const struct vector {
    const char *a, *b, *w, *y, *pa, *pb, *k, *hash, *kca, *kcb, *tag_a, *tag_b;
} vectors[] = {
    {
        "server", "client",
        "2ee57912099d31560b3a44b1184b9b4866e904c49d12ac5042c97dca461b1a5f",
        "dcb60106f276b02606d8ef0a328c02e4b629f84f89786af5befb0bc75b6e66be",
        "04a56fa807caaa53a4d28dbb9853b9815c61a411118a6fe516a8798434751470f9"
        "010153ac33d0d5f2047ffdb1a3e42c9b4e6be662766e1eeb4116988ede5f912c",
        "0406557e482bd03097ad0cbaa5df82115460d951e3451962f1eaf4367a420676d0"
        "9857ccbc522686c83d1852abfa8ed6e4a1155cf8f1543ceca528afb591a1e0b7",
        "0412af7e89717850671913e6b469ace67bd90a4df8ce45c2af19010175e37eed69"
        "f75897996d539356e2fa6a406d528501f907e04d97515fbe83db277b715d3325",
        "0e0672dc86f8e45565d338b0540abe69"
        "15bdf72e2b35b5c9e5663168e960a91b",
        "00c12546835755c86d8c0db7851ae86f",
        "a9fa3406c3b781b93d804485430ca27a",
        "58ad4aa88e0b60d5061eb6b5dd93e80d9c4f00d127c65b3b35b1b5281fee38f0",
        "d3e2e547f1ae04f2dbdbf0fc4b79f8ecff2dff314b5d32fe9fcef2fb26dc459b",
    },
    {
        "", "client",
        "0548d8729f730589e579b0475a582c1608138ddf7054b73b5381c7e883e2efae",
        "903023b6598908936ea7c929bd761af6039577a9c3f9581064187c3049d87065",
        "04a897b769e681c62ac1c2357319a3d363f610839c4477720d24cbe32f5fd85f44"
        "fb92ba966578c1b712be6962498834078262caa5b441ecfa9d4a9485720e918a",
        "04e0f816fd1c35e22065d5556215c097e799390d16661c386e0ecc84593974a61b"
        "881a8c82327687d0501862970c64565560cb5671f696048050ca66ca5f8cc7fc",
        "048f83ec9f6e4f87cc6f9dc740bdc2769725f923364f01c84148c049a39a735ebd"
        "a82eac03e00112fd6a5710682767cff5361f7e819e53d8d3c3a2922e0d837aa6",
        "642f05c473c2cd79909f9a841e2f30a7"
        "0bf89b18180af97353ba198789c2b963",
        "c6be376fc7cd1301fd0a13adf3e7bffd",
        "b7243f4ae60440a49b3f8cab3c1fba07",
        "47d29e6666af1b7dd450d571233085d7a9866e4d49d2645e2df975489521232b",
        "3313c5cefc361d27fb16847a91c2a73b766ffa90a4839122a9b70a2f6bd1d6df",
    },
    {
        "server", "",
        "626e0cdc7b14c9db3e52a0b1b3a768c98e37852d5db30febe0497b14eae8c254",
        "b6a4fc8dbb629d4ba51d6f91ed1532cf87adec98f25dd153a75accafafedec16",
        "04f88fb71c99bfffaea370966b7eb99cd4be0ff1a7d335caac4211c4afd855e2e1"
        "5a873b298503ad8ba1d9cbb9a392d2ba309b48bfd7879aefd0f2cea6009763b0",
        "040c269d6be017dccb15182ac6bfcd9e2a14de019dd587eaf4bdfd353f031101e7"
        "cca177f8eb362a6e83e7d5e729c0732e1b528879c086f39ba0f31a9661bd34db",
        "0445ee233b8ecb51ebd6e7da3f307e88a1616bae2166121221fdc0dadb986afaf3"
        "ec8a988dc9c626fa3b99f58a7ca7c9b844bb3e8dd9554aafc5b53813504c1cbe",
        "005184ff460da2ce59062c87733c299c"
        "3521297d736598fc0a1127600efa1afb",
        "f3da53604f0aeecea5a33be7bddf6edf",
        "9e3f86848736f159bd92b6e107ec6799",
        "bc9f9bbe99f26d0b2260e6456e05a86196a3307ec6663a18bf6ac825736533b2",
        "c2370e1bf813b086dff0d834e74425a06e6390f48f5411900276dcccc5a297ec",
    },
    {
        "", "",
        "7bf46c454b4c1b25799527d896508afd5fc62ef4ec59db1efb49113063d70cca",
        "d7a66f64074a84652d8d623a92e20c9675c61cb5b4f6a0063e4648a2fdc02d53",
        "04a65b367a3f613cf9f0654b1b28a1e3a8a40387956c8ba6063e8658563890f46c"
        "a1ef6a676598889fc28de2950ab8120b79a5ef1ea4c9f44bc98f585634b46d66",
        "04589f13218822710d98d8b2123a079041052d9941b9cf88c6617ddb2fcc049466"
        "2eea8ba6b64692dc318250030c6af045cb738bc81ba35b043c3dcb46adf6f58d",
        "041a3c03d51b452537ca2a1fea6110353c6d5ed483c4f0f86f4492ca3f378d40a9"
        "94b4477f93c64d928edbbcd3e85a7c709b7ea73ee97986ce3d1438e135543772",
        "fc6374762ba5cf11f4b2caa08b2cd1b9"
        "907ae0e26e8d6234318d91583cd74c86",
        "5dbd2f477166b7fb6d61febbd77a5563",
        "7689b4654407a5faeffdc8f18359d8a3",
        "dfb4db8d48ae5a675963ea5e6c19d98d4ea028d8e898dad96ea19a80ade95dca",
        "d0f0609d1613138d354f7e95f19fb556bf52d751947241e8c7118df5ef0ae175",
    },
};

static void decode(unsigned char *out, size_t n, const char *hex)
{
    CHECK(strlen(hex) == 2 * n);
    for (size_t i = 0; i < n; ++i)
        CHECK(sscanf(hex + 2 * i, "%2hhx", out + i) == 1);
}

static void check(const unsigned char *actual, size_t n, const char *hex)
{
    unsigned char expected[65];
    CHECK(n <= sizeof expected);
    decode(expected, n, hex);
    CHECK(memcmp(actual, expected, n) == 0);
}

/* All six fields in these vectors are shorter than 256 bytes. */
static unsigned char *field(unsigned char *dst, const void *src, size_t n)
{
    memset(dst, 0, 8);
    dst[0] = (unsigned char)n;
    memcpy(dst + 8, src, n);
    return dst + 8 + n;
}

static void confirmation(const unsigned char *key, const unsigned char *tt,
                         size_t len, const char *expected)
{
    br_hmac_key_context kc;
    br_hmac_context mac;
    unsigned char tag[32];
    br_hmac_key_init(&kc, &br_sha256_vtable, key, 16);
    br_hmac_init(&mac, &kc, 0);
    br_hmac_update(&mac, tt, len);
    CHECK(br_hmac_out(&mac, tag) == sizeof tag);
    check(tag, sizeof tag, expected);
}

static void run(const struct vector *v)
{
    unsigned char w[32], y[32], pa[65], pb[65], k[65];
    unsigned char tt[287], hash[32], keys[32];
    br_sha256_context sha;
    br_hkdf_context hkdf;

    decode(w, sizeof w, v->w);
    decode(y, sizeof y, v->y);
    decode(pa, sizeof pa, v->pa);
    CHECK(od_hal_crypto_spake2_share(pb, y, w) == OD_HAL_CRYPTO_OK);
    check(pb, sizeof pb, v->pb);
    CHECK(od_hal_crypto_spake2_secret(k, y, w, pa) == OD_HAL_CRYPTO_OK);
    check(k, sizeof k, v->k);

    unsigned char *t = field(tt, v->a, strlen(v->a));
    t = field(t, v->b, strlen(v->b));
    t = field(t, pa, sizeof pa);
    t = field(t, pb, sizeof pb);
    t = field(t, k, sizeof k);
    t = field(t, w, sizeof w);
    size_t len = (size_t)(t - tt);
    br_sha256_init(&sha);
    br_sha256_update(&sha, tt, len);
    br_sha256_out(&sha, hash);
    check(hash, sizeof hash, v->hash);

    br_hkdf_init(&hkdf, &br_sha256_vtable, BR_HKDF_NO_SALT, 0);
    br_hkdf_inject(&hkdf, hash + 16, 16);
    br_hkdf_flip(&hkdf);
    CHECK(br_hkdf_produce(&hkdf, "ConfirmationKeys", 16, keys, sizeof keys) == sizeof keys);
    check(keys, 16, v->kca);
    check(keys + 16, 16, v->kcb);
    confirmation(keys, tt, len, v->tag_a);
    confirmation(keys + 16, tt, len, v->tag_b);
}

static void special_points(void)
{
    uint8_t y[32] = {0}, w[32] = {0}, k[65];
    y[31] = w[31] = 1;
    CHECK(od_hal_crypto_spake2_secret(k, y, w, od_spake2_m) == OD_HAL_CRYPTO_BAD_POINT);
    enum od_hal_crypto_status status = od_hal_crypto_spake2_secret(k, y, w, od_spake2_minus_m);
    if (status == OD_HAL_CRYPTO_OK) {
        /* -2M */
        check(k, sizeof k, "04d16089d3e325f7848fed7dc4720232f10eb74ba9668ba8801414c9729bf3e39e"
                           "575222314c915300f710daf0e109c265e859dc875543bfe58d047b7e0f062434");
    } else {
        CHECK(status == OD_HAL_CRYPTO_BAD_POINT);
    }
}

int main(void)
{
    for (size_t i = 0; i < sizeof vectors / sizeof vectors[0]; ++i)
        run(&vectors[i]);
    special_points();
    return 0;
}
