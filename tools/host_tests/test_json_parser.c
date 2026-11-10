/* =============================================================================
 * tools/host_tests/test_json_parser.c - MQTT result parser tests
 * =============================================================================
 *
 * This file replicates the logic of handle_result_message() from main/mqtt.c
 * using cJSON, to run on the PC. If you change the parser in the firmware,
 * change it here too.
 *
 * Dependency: cJSON (same version as espressif/cjson: 1.7.x).
 * run_all.sh/ps1 downloads it automatically to external/cJSON/ on first
 * run.
 * ========================================================================== */

/* Native dependencies */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Third-party dependencies */
#include "cJSON.h"

/* ------------------------- Logic equivalent to mqtt.c --------------------- */

static bool json_id_from_string(const char *s, uint32_t *out)
{
    if(s == NULL || *s == '\0') return false;

    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 10);

    if(endp == s || *endp != '\0' || v > UINT32_MAX) return false;

    *out = (uint32_t)v;
    return true;
}

/* Returns true if the parse succeeded. Fills id/approved. */
static bool parse_result(const char *data, int len,
                         uint32_t *id_out, bool *approved_out)
{
    if(data == NULL || len <= 0) return false;

    cJSON *root = cJSON_ParseWithLength(data, (size_t)len);

    if(root == NULL) return false;

    if(!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return false;
    }

    /* ----- Field "id" ----- */
    cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    uint32_t image_id = 0;
    bool id_ok = false;

    if(id_item == NULL)
    {
        /* id_ok remains false */
    }
    else if(cJSON_IsNumber(id_item))
    {
        double v = id_item->valuedouble;

        if(v >= 0.0 && v <= (double)UINT32_MAX)
        {
            image_id = (uint32_t)v;
            id_ok    = true;
        }
    }
    else if(cJSON_IsString(id_item))
    {
        id_ok = json_id_from_string(id_item->valuestring, &image_id);
    }

    if(!id_ok)
    {
        cJSON_Delete(root);
        return false;
    }

    /* ----- Field "resultado" ----- */
    cJSON *res_item = cJSON_GetObjectItemCaseSensitive(root, "resultado");

    if(res_item == NULL || !cJSON_IsString(res_item) ||
       res_item->valuestring == NULL)
    {
        cJSON_Delete(root);
        return false;
    }

    bool approved;

    if(strcasecmp(res_item->valuestring, "aprovado") == 0)
    {
        approved = true;
    }
    else if(strcasecmp(res_item->valuestring, "reprovado") == 0)
    {
        approved = false;
    }
    else
    {
        cJSON_Delete(root);
        return false;
    }

    if(id_out)       *id_out       = image_id;
    if(approved_out) *approved_out = approved;

    cJSON_Delete(root);
    return true;
}

/* ------------------------- Test framework -------------------------------- */

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT_TRUE(cond, msg)                                                  \
do                                                                              \
{                                                                               \
    if(cond)                                                                    \
    {                                                                           \
        printf("  [PASS] %s\n", msg);                                           \
        g_pass++;                                                               \
    }                                                                           \
    else                                                                        \
    {                                                                           \
        printf("  [FAIL] %s\n", msg);                                           \
        g_fail++;                                                               \
    }                                                                           \
}                                                                               \
while(0)

#define ASSERT_FALSE(cond, msg) ASSERT_TRUE(!(cond), msg)

#define CHECK_PARSE(str, exp_ok, exp_id, exp_approved, desc)                    \
do                                                                              \
{                                                                               \
    uint32_t _id   = 0xDEAD;                                                    \
    bool     _appr = false;                                                     \
    bool     _ok   = parse_result((str), (int)strlen(str), &_id, &_appr);       \
    if(!(exp_ok))                                                               \
    {                                                                           \
        ASSERT_FALSE(_ok, desc " -> rejected");                                 \
    }                                                                           \
    else                                                                        \
    {                                                                           \
        ASSERT_TRUE(_ok && _id == (exp_id) && _appr == (exp_approved),          \
                    desc " -> accepted, id and result correct");                \
    }                                                                           \
}                                                                               \
while(0)

/* ------------------------- Test cases ------------------------------------ */

static void test_valid(void)
{
    printf("[CASE] valid JSON\n");
    CHECK_PARSE("{\"id\":123,\"resultado\":\"aprovado\"}",
                true, 123, true, "default approved");
    CHECK_PARSE("{\"id\":456,\"resultado\":\"reprovado\"}",
                true, 456, false, "default rejected");
    CHECK_PARSE("{ \"id\" : 789 , \"resultado\" : \"APROVADO\" }",
                true, 789, true, "whitespace and uppercase");
    CHECK_PARSE("{\"resultado\":\"reprovado\",\"id\":42}",
                true, 42, false, "swapped field order");
    CHECK_PARSE("{\"id\":\"1234\",\"resultado\":\"aprovado\"}",
                true, 1234, true, "id as string");
    CHECK_PARSE("{\"id\":1,\"resultado\":\"aprovado\",\"extra\":99}",
                true, 1, true, "extra field ignored");
    CHECK_PARSE("{\"outro\":true,\"id\":7,\"resultado\":\"reprovado\"}",
                true, 7, false, "extra field before");
}

static void test_invalid(void)
{
    printf("[CASE] invalid JSON\n");
    CHECK_PARSE("", false, 0, false, "empty string");
    CHECK_PARSE("not json at all", false, 0, false, "free text");
    CHECK_PARSE("{\"id\":123}", false, 0, false, "missing resultado field");
    CHECK_PARSE("{\"resultado\":\"aprovado\"}", false, 0, false, "missing id field");
    CHECK_PARSE("{\"id\":123,\"resultado\":\"talvez\"}",
                false, 0, false, "unknown resultado");
    CHECK_PARSE("{\"id\":-1,\"resultado\":\"aprovado\"}",
                false, 0, false, "negative id");
    CHECK_PARSE("{\"id\":12345678901,\"resultado\":\"aprovado\"}",
                false, 0, false, "id above uint32");
    CHECK_PARSE("{\"id\":\"abc\",\"resultado\":\"aprovado\"}",
                false, 0, false, "non-numeric id string");
    CHECK_PARSE("{\"id\":123,\"resultado\":123}",
                false, 0, false, "numeric resultado (not a string)");
    CHECK_PARSE("{\"id\":123,\"resultado\":\"aprovado\"",
                false, 0, false, "missing }");
}

static void test_edge_cases(void)
{
    printf("[CASE] edge cases\n");
    CHECK_PARSE("{\"id\":0,\"resultado\":\"aprovado\"}",
                true, 0, true, "id=0 accepted");
    CHECK_PARSE("{\"id\":4294967295,\"resultado\":\"reprovado\"}",
                true, 4294967295u, false, "id=UINT32_MAX");
}

int main(void)
{
    printf("=== json_parser (cJSON) tests ===\n");
    test_valid();
    test_invalid();
    test_edge_cases();
    printf("\n=== Result: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? (0) : (1);
}