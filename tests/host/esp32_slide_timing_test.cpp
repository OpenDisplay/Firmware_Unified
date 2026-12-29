#include "od_log.h"

#if OD_LOG_LEVEL == OD_LOG_DEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include "od_action.h"
#include "od_hal_log.h"
#include "od_hal_time.h"
#include "opendisplay_structs.h"

static unsigned now, lines;
static char line[576], previous[576];

uint32_t od_hal_uptime_ms() { return now; }
bool od_hal_log_is_open() { return true; }
uint32_t od_hal_log_cycle_count() { return 1; }
void od_hal_log_flush() {}
void od_hal_log_write(char *record, size_t len)
{
    assert(len < sizeof line);
    now += 50;  // Blocking UART.
    memcpy(previous, line, sizeof line);
    memcpy(line, record, len + 1);
    ++lines;
}

int main()
{
    od_log_init();
    od_slide_button(10);
    od_slide_action(OD_TRIG_BUTTON_PRESS);
    now = 30;
    od_slide_begin(OD_ACTION_EFF_DISPLAY_SHUFFLE);
    od_slide_stage(SLIDE_SCAN);
    od_slide_mount(SLIDE_BUS);
    now += 5;
    od_slide_mount(SLIDE_CARD_INIT);
    now += 8;
    od_slide_mount(SLIDE_IDENTITY);
    now += 2;
    od_slide_mount(SLIDE_FS);
    now += 4;
    od_slide_mount(SLIDE_IDLE);
    od_slide_inserted(true);
    od_slide_header();
    now += 81;
    od_slide_stage(SLIDE_FIND);
    now += 10;
    od_slide_stage(SLIDE_IDLE);
    od_slide_source(2);
    od_slide_queue(true);
    now += 7;
    od_slide_service();
    now += 6;
    od_slide_stage(SLIDE_OPEN);
    now += 9;
    od_slide_stage(SLIDE_LOAD);
    od_slide_payload(48000);
    now += 30;
    od_slide_stage(SLIDE_RECHECK);
    now += 12;
    od_slide_stage(SLIDE_INIT);
    od_slide_probe(true);
    od_slide_stage(SLIDE_POWER);
    now += 200;
    od_slide_probe(false);
    od_slide_stage(SLIDE_CARDWAIT);
    now += 300;
    od_slide_stage(SLIDE_POWER);
    now += 800;
    od_slide_stage(SLIDE_INIT);
    now += 40;
    od_slide_stage(SLIDE_SEND);
    now += 70;
    od_slide_stage(SLIDE_IDLE);
    now += 2;
    od_slide_stage(SLIDE_REFRESH);
    now += 5000;
    od_slide_refreshed(true);
    now += 200;  // Shutdown is outside refresh.
    od_slide_finish();
    assert(!lines);
    od_slide_flush();
    assert(lines == 1 && strstr(line,
        "slide: what=SHUFFLE trigger=button source=card result=drawn t1=1606 press=20 step=110 scan=100 find=10"
        " queue=7 snapshot=6 open=9 load=30 recheck=12 cardwait=300 power=800 init=40 send=70 refresh=5000"
        " mounts=1 mount=19 bus=5 cardinit=8 identity=2 fs=4 headers=1 bytes=48000 inserted=yes"
        " probe=yes probe_ms=200 rest=2 lost=0\r\n"));
    printf("%s", line);

    od_slide_host();
    od_slide_source(1);
    od_slide_queue(true);
    od_slide_host();
    od_slide_header();
    od_slide_queue(false);
    od_slide_flush();
    assert(lines == 1);  // The first draw is still queued.
    od_slide_drop();
    od_slide_drop();
    assert(lines == 1);
    od_slide_flush();
    assert(strstr(previous, "result=nothing_queued") && strstr(previous, "headers=1"));
    assert(lines == 3 && strstr(line, "source=flash result=no_refresh") && strstr(line, "headers=0"));
    od_slide_host();
    od_slide_source(2);
    od_slide_queue(true);
    od_slide_host();
    od_slide_queue(true);
    od_slide_service();
    od_slide_flush();
    assert(lines == 3);
    od_slide_stage(SLIDE_LOAD);
    now += 3;
    od_slide_finish();
    od_slide_flush();
    assert(strstr(previous, "source=card result=no_refresh"));
    assert(lines == 5 && strstr(line, "source=unknown result=no_refresh t1=3 press=0") && strstr(line, "load=3")
           && strstr(line, "mounts=0") && strstr(line, "inserted=unknown probe=no probe_ms=0 rest=0"));

    od_slide_button(now - 20);  // Edge during the last write.
    od_slide_action(OD_TRIG_BUTTON_PRESS);
    now += 7;
    od_slide_begin(OD_ACTION_EFF_DISPLAY_NEXT);
    od_slide_queue(false);
    od_slide_flush();
    assert(strstr(line, "t1=27 press=27 "));
    od_slide_begin(OD_ACTION_EFF_DISPLAY_PREV);
    od_slide_queue(false);
    od_slide_flush();
    assert(strstr(line, "t1=77 press=77 "));
}
#else
int main()
{
    OD_SLIDE(begin(undefined_in_release));
    OD_SLIDE(finish());
}
#endif
