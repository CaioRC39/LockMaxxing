/* =============================================================================
 * tools/host_tests/test_state_machine.c - Tests for main/state_machine.c
 * =============================================================================
 * Compiles the REAL .c file (via include) and exercises every transition.
 * If the state_machine.c logic changes, this test reflects the change.
 * ========================================================================== */

/* Native dependencies */
#include <stdio.h>

/* Project dependencies (System Under Test - included to expose statics) */
#include "state_machine.c"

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

/* ----------------------------------------- Happy path ---------------------- */
static void test_happy_path(void)
{
    printf("[CASE] happy path (approved)\n");
    sm_init();
    ASSERT_EQ(sm_get_state(), SM_STATE_INIT, "init -> INIT");
    sm_process_event(SM_EVENT_NETWORK_READY);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "NETWORK_READY -> IDLE");
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    ASSERT_EQ(sm_get_state(), SM_STATE_CAPTURING, "TRIGGER_CAPTURE -> CAPTURING");
    sm_process_event(SM_EVENT_CAPTURE_OK);
    ASSERT_EQ(sm_get_state(), SM_STATE_SENDING, "CAPTURE_OK -> SENDING");
    sm_process_event(SM_EVENT_SEND_OK);
    ASSERT_EQ(sm_get_state(), SM_STATE_WAITING, "SEND_OK -> WAITING");
    sm_process_event(SM_EVENT_RESULT_APPROVED);
    ASSERT_EQ(sm_get_state(), SM_STATE_APPLYING, "RESULT_APPROVED -> APPLYING");
    sm_process_event(SM_EVENT_APPLY_DONE);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "APPLY_DONE -> IDLE");
}

/* ----------------------------------------- Rejected path ----------------- */
static void test_rejected_path(void)
{
    printf("[CASE] rejected path\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_RESULT_REJECTED);
    ASSERT_EQ(sm_get_state(), SM_STATE_APPLYING, "RESULT_REJECTED -> APPLYING");
    sm_process_event(SM_EVENT_APPLY_DONE);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "APPLY_DONE -> IDLE");
}

/* ----------------------------------------- All error paths --------------- */
static void test_error_paths(void)
{
    printf("[CASE] capture failure\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_FAILED);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "CAPTURE_FAILED -> ERROR");
    sm_process_event(SM_EVENT_RESET);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "RESET -> IDLE");

    printf("[CASE] capture timeout\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_TIMEOUT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "CAPTURE_TIMEOUT -> ERROR");

    printf("[CASE] send failure\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_FAILED);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "SEND_FAILED -> ERROR");

    printf("[CASE] result timeout\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_RESULT_TIMEOUT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "RESULT_TIMEOUT -> ERROR");

    printf("[CASE] invalid result\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_RESULT_INVALID);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "RESULT_INVALID -> ERROR");

    printf("[CASE] network down in SENDING\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_NETWORK_DOWN);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "NETWORK_DOWN in SENDING -> ERROR");

    printf("[CASE] network down in WAITING\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_NETWORK_DOWN);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "NETWORK_DOWN in WAITING -> ERROR");
}

/* ----------------------------------------- Invalid events are ignored --- */
static void test_invalid_events_ignored(void)
{
    printf("[CASE] invalid events in IDLE are ignored\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "setup: in IDLE");

    sm_process_event(SM_EVENT_CAPTURE_OK);        /* invalid in IDLE */
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "CAPTURE_OK in IDLE ignored");
    sm_process_event(SM_EVENT_SEND_OK);           /* invalid in IDLE */
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "SEND_OK in IDLE ignored");
    sm_process_event(SM_EVENT_RESULT_APPROVED);   /* invalid in IDLE */
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "RESULT_APPROVED in IDLE ignored");
    sm_process_event(SM_EVENT_APPLY_DONE);        /* invalid in IDLE */
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "APPLY_DONE in IDLE ignored");
    sm_process_event(SM_EVENT_RESET);             /* invalid in IDLE */
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "RESET in IDLE ignored");
}

/* ----------------------------------------- NETWORK_DOWN in IDLE is a no-op */
static void test_network_down_in_idle(void)
{
    printf("[CASE] NETWORK_DOWN in IDLE does not abort\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_NETWORK_DOWN);
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "NETWORK_DOWN in IDLE keeps IDLE");
}

/* ----------------------------------------- ABORT from any state ---------- */
static void test_abort_from_any_state(void)
{
    printf("[CASE] ABORT from any state -> ERROR\n");

    /* Aborts from INIT */
    sm_init();
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in INIT -> ERROR");

    /* Aborts from IDLE */
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in IDLE -> ERROR");

    /* Aborts from CAPTURING */
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in CAPTURING -> ERROR");

    /* Aborts from SENDING */
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in SENDING -> ERROR");

    /* Aborts from WAITING */
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in WAITING -> ERROR");

    /* Aborts from APPLYING */
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    sm_process_event(SM_EVENT_CAPTURE_OK);
    sm_process_event(SM_EVENT_SEND_OK);
    sm_process_event(SM_EVENT_RESULT_APPROVED);
    sm_process_event(SM_EVENT_ABORT);
    ASSERT_EQ(sm_get_state(), SM_STATE_ERROR, "ABORT in APPLYING -> ERROR");
}

/* ----------------------------------------- force idle -------------------- */
static void test_force_idle(void)
{
    printf("[CASE] sm_force_idle from any state\n");
    sm_init();
    sm_process_event(SM_EVENT_NETWORK_READY);
    sm_process_event(SM_EVENT_TRIGGER_CAPTURE);
    ASSERT_EQ(sm_get_state(), SM_STATE_CAPTURING, "setup: in CAPTURING");
    sm_force_idle();
    ASSERT_EQ(sm_get_state(), SM_STATE_IDLE, "force_idle from CAPTURING -> IDLE");
}

/* ----------------------------------------- state/event names ------------- */
static void test_names(void)
{
    printf("[CASE] human-readable names\n");
    ASSERT_EQ((long)sm_get_state_name(SM_STATE_IDLE)[0], (long)'I',
              "IDLE name starts with 'I'");
    ASSERT_EQ((long)sm_get_event_name(SM_EVENT_ABORT)[0], (long)'A',
              "ABORT name starts with 'A'");
    ASSERT_EQ((long)sm_get_state_name((sm_state_t)999)[0], (long)'U',
              "invalid state returns 'UNKNOWN'");
    ASSERT_EQ((long)sm_get_event_name((sm_event_t)999)[0], (long)'U',
              "invalid event returns 'UNKNOWN'");
}

int main(void)
{
    printf("=== state_machine tests ===\n");
    test_happy_path();
    test_rejected_path();
    test_error_paths();
    test_invalid_events_ignored();
    test_network_down_in_idle();
    test_abort_from_any_state();
    test_force_idle();
    test_names();

    printf("\n=== Result: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? (0) : (1);
}