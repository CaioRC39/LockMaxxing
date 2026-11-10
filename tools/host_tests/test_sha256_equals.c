/* =============================================================================
 * tools/host_tests/test_sha256_equals.c - Tests for ota_sha256_hex_equals
 * =============================================================================
 *
 * WARNING: COPY of the function in main/ota_common.c. If you change the real
 * function, update this copy too.
 *
 * The function is pure character comparison, with no dependency on PSA or
 * mbedtls - that is why it is easy to copy it here without mocks.
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdio.h>

#define OTA_SHA256_HEX_LEN 64

/* ---------------- Copy of ota_sha256_hex_equals --------------------------- */
static bool ota_sha256_hex_equals(const char *a, const char *b)
{
    if(a == NULL || b == NULL) return false;

    for(int i = 0; i < OTA_SHA256_HEX_LEN; i++)
    {
        char ca = a[i];
        char cb = b[i];

        if(ca == '\0' || cb == '\0') return false;

        if(ca >= 'A' && ca <= 'F') ca = (char)(ca - 'A' + 'a');
        if(cb >= 'A' && cb <= 'F') cb = (char)(cb - 'A' + 'a');

        if(ca != cb) return false;
    }

    return (a[OTA_SHA256_HEX_LEN] == '\0' && b[OTA_SHA256_HEX_LEN] == '\0');
}

/* ------------------------- Framework ------------------------------------- */

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT_EQ(actual, expected, msg)                                        \
do                                                                              \
{                                                                               \
    long _a = (long)(actual);                                                   \
    long _e = (long)(expected);                                                 \
    if(_a == _e)                                                                \
    {                                                                           \
        printf("  [PASS] %s\n", msg);                                           \
        g_pass++;                                                               \
    }                                                                           \
    else                                                                        \
    {                                                                           \
        printf("  [FAIL] %s (got %ld, expected %ld)\n", msg, _a, _e);           \
        g_fail++;                                                               \
    }                                                                           \
}                                                                               \
while(0)

int main(void)
{
    printf("=== ota_sha256_hex_equals tests ===\n");

    /* Example hash (32 bytes in hex = 64 chars) */
    const char *h_lower = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char *h_upper = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
    const char *h_dif   = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdee";
    const char *h_short = "0123456789abcdef";
    const char *h_long  = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdefZZZ";

    printf("[CASE] valid comparisons\n");
    ASSERT_EQ(ota_sha256_hex_equals(h_lower, h_lower), true,  "equal, both lowercase");
    ASSERT_EQ(ota_sha256_hex_equals(h_upper, h_upper), true,  "equal, both uppercase");
    ASSERT_EQ(ota_sha256_hex_equals(h_lower, h_upper), true,  "case-insensitive");

    printf("[CASE] differences\n");
    ASSERT_EQ(ota_sha256_hex_equals(h_lower, h_dif),   false, "1 char different");
    ASSERT_EQ(ota_sha256_hex_equals(h_short, h_lower), false, "short string on left");
    ASSERT_EQ(ota_sha256_hex_equals(h_long,  h_lower), false, "garbage after 64 chars");
    ASSERT_EQ(ota_sha256_hex_equals(h_lower, h_short), false, "short string on right");

    printf("[CASE] NULL\n");
    ASSERT_EQ(ota_sha256_hex_equals(NULL, h_lower), false, "first NULL");
    ASSERT_EQ(ota_sha256_hex_equals(h_lower, NULL), false, "second NULL");
    ASSERT_EQ(ota_sha256_hex_equals(NULL, NULL),    false, "both NULL");

    printf("\n=== Result: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? (0) : (1);
}