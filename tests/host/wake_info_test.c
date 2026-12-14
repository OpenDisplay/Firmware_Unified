/* wake_info_test.c -- host tests for the MsdWakeInfo encoder and its PowerOption slot. */
#include "od_wake_info.h"
#include "opendisplay_structs.h"

#include <stdio.h>
#include <string.h>

static unsigned g_checks, g_failures;
static const char *g_case = "(none)";
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failures; \
    printf("FAIL %s:%d [%s] %s\n", __FILE__, __LINE__, g_case, #c); } } while (0)
#define CASE(n) (g_case = (n))

static void test_slot(void)
{
    struct PowerOption po;
    memset(&po, 0, sizeof po);

    CASE("flag clear publishes nothing, even at index 0");
    CHECK(od_wake_info_slot(&po) == OD_WAKE_INFO_NO_SLOT);
    CASE("flag set, index 0");
    po.sleep_flags = OD_SLEEP_FLAG_ADV_WAKE_INFO;
    CHECK(od_wake_info_slot(&po) == 0u);
    CASE("last index the block fits at");
    po.wake_info_byte_index = 7u;
    CHECK(od_wake_info_slot(&po) == 7u);
    CASE("index past the end");
    po.wake_info_byte_index = 8u;
    CHECK(od_wake_info_slot(&po) == OD_WAKE_INFO_NO_SLOT);
    po.wake_info_byte_index = 0xFFu;
    CHECK(od_wake_info_slot(&po) == OD_WAKE_INFO_NO_SLOT);
    CASE("other sleep flags do not enable it");
    po.sleep_flags = OD_SLEEP_FLAG_BUTTON_WAKE_DISABLE;
    po.wake_info_byte_index = 2u;
    CHECK(od_wake_info_slot(&po) == OD_WAKE_INFO_NO_SLOT);
    CASE("NULL");
    CHECK(od_wake_info_slot(NULL) == OD_WAKE_INFO_NO_SLOT);
}

static void test_span(void)
{
    CASE("seconds");
    CHECK(od_sleep_span_encode(0u) == OD_SLEEP_SPAN_NO_TIMED_WAKE);
    CHECK(od_sleep_span_encode(600u) == 600u);
    CHECK(od_sleep_span_encode(32767u) == 32767u);
    CASE("minutes, rounded up");
    CHECK(od_sleep_span_encode(32768u) == (0x8000u | 547u));    /* 546.13 min */
    CHECK(od_sleep_span_encode(65535u) == (0x8000u | 1093u));
    CHECK(od_sleep_span_encode(604800u) == (0x8000u | 10080u)); /* 7 days */
    CASE("minutes capped short of the UNKNOWN marker");
    CHECK(od_sleep_span_encode(0xFFFFFFFFu) == 0xFFFEu);
}

static void test_encode(void)
{
    uint8_t out[OD_WAKE_INFO_LEN];
    struct od_wake_info_inputs in;

    CASE("RTC power-on, 19.2 s left, 10 min cycle");
    memset(&in, 0, sizeof in);
    in.cause = OD_WAKE_CAUSE_RTC_POWER_ON;
    in.sleep_scheduled = true;
    in.sleep_in_ms = 19200u;
    in.next_sleep_known = true;
    in.next_sleep_s = 600u;
    od_wake_info_encode(&in, out);
    CHECK(out[0] == 0x04u && out[1] == 20u && out[2] == 0x58u && out[3] == 0x02u);

    CASE("flags and override");
    in.cause = OD_WAKE_CAUSE_TIMER;
    in.sleep_override = true;
    in.next_sleep_s = 86400u;   /* 1440 min */
    od_wake_info_encode(&in, out);
    CHECK(out[0] == (0x02u | OD_WAKE_INFO_FLAG_SLEEP_OVERRIDE));
    CHECK(out[2] == (uint8_t)1440u && out[3] == (uint8_t)(0x80u | (1440u >> 8)));

    CASE("sleep_in clamps below the NONE marker");
    in.sleep_in_ms = 600000u;
    od_wake_info_encode(&in, out);
    CHECK(out[1] == OD_WAKE_INFO_SLEEP_IN_MAX_S);
    in.sleep_in_ms = 0u;
    od_wake_info_encode(&in, out);
    CHECK(out[1] == 0u);

    CASE("not scheduled, external power, unknown length");
    memset(&in, 0, sizeof in);
    in.cause = OD_WAKE_CAUSE_POWER_ON;
    in.external_power = true;
    od_wake_info_encode(&in, out);
    CHECK(out[0] == (0x01u | OD_WAKE_INFO_FLAG_EXTERNAL_POWER));
    CHECK(out[1] == OD_WAKE_INFO_SLEEP_IN_NONE && out[2] == 0xFFu && out[3] == 0xFFu);

    CASE("cause out of range is OTHER");
    in.cause = 200u;
    in.external_power = false;
    od_wake_info_encode(&in, out);
    CHECK(out[0] == OD_WAKE_CAUSE_OTHER);

    CASE("NULL inputs");
    od_wake_info_encode(NULL, out);
    CHECK(out[0] == 0u && out[1] == 0xFFu && out[2] == 0xFFu && out[3] == 0xFFu);
    od_wake_info_encode(&in, NULL);   /* must not crash */
}

int main(void)
{
    test_slot();
    test_span();
    test_encode();
    printf("wake_info: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
