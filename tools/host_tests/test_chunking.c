/* =============================================================================
 * tools/host_tests/test_chunking.c - Chunking math tests
 * =============================================================================
 * The (len + CHUNK - 1) / CHUNK formula is used in tasks.c, and the Python
 * server trusts the count from the JSON metadata. Testing it in isolation
 * ensures there is no off-by-one at the boundaries.
 * ========================================================================== */

/* Native dependencies */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Must match CONFIG_MQTT_CHUNK_SIZE in main/config.h. */
#define CHUNK_SIZE 2048

static int g_pass = 0;
static int g_fail = 0;

static uint16_t calc_total_chunks(size_t len)
{
    return (uint16_t)((len + CHUNK_SIZE - 1) / CHUNK_SIZE);
}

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
    printf("=== chunking tests ===\n");

    printf("[CASE] exact boundaries\n");
    ASSERT_EQ(calc_total_chunks(1),                    1, "1 byte -> 1 chunk");
    ASSERT_EQ(calc_total_chunks(CHUNK_SIZE - 1),       1, "2047 -> 1 chunk");
    ASSERT_EQ(calc_total_chunks(CHUNK_SIZE),           1, "2048 -> 1 chunk");
    ASSERT_EQ(calc_total_chunks(CHUNK_SIZE + 1),       2, "2049 -> 2 chunks");
    ASSERT_EQ(calc_total_chunks(2 * CHUNK_SIZE - 1),   2, "4095 -> 2 chunks");
    ASSERT_EQ(calc_total_chunks(2 * CHUNK_SIZE),       2, "4096 -> 2 chunks");
    ASSERT_EQ(calc_total_chunks(2 * CHUNK_SIZE + 1),   3, "4097 -> 3 chunks");

    printf("[CASE] typical image sizes\n");
    ASSERT_EQ(calc_total_chunks(10240),  5, "10 KB -> 5 chunks");
    ASSERT_EQ(calc_total_chunks(38914), 20, "38 KB typical -> 20 chunks");
    ASSERT_EQ(calc_total_chunks(51200), 25, "50 KB -> 25 chunks");

    printf("[CASE] protocol maximum\n");
    /* 65535 chunks * 2048 = 134,215,680 bytes. Above that, uint16 overflow.
     * The firmware caps at 200 KB (CONFIG_IMAGE_MAX_SIZE), so it never
     * gets close. */
    ASSERT_EQ(calc_total_chunks(100 * 1024), 50, "100 KB -> 50 chunks");
    ASSERT_EQ(calc_total_chunks(200 * 1024), 100, "200 KB -> 100 chunks");

    printf("[CASE] zero bytes (edge)\n");
    /* The formula yields 0. In practice, we never call it with len=0 (the
     * camera fails first). */
    ASSERT_EQ(calc_total_chunks(0), 0, "0 bytes -> 0 chunks (no division by zero)");

    printf("\n=== Result: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? (0) : (1);
}