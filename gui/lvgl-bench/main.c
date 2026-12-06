// SPDX-License-Identifier: MIT
// LVGL bench for the Nokia E72 (ARM1176, 320x240, no GPU): fbdev display + evdev keypad.
//
//   lvgl-bench benchmark          run all benchmark scenes, print the summary, exit
//   lvgl-bench widgets            widgets demo (keypad navigation), runs until killed
//   lvgl-bench keypad             keypad/encoder demo
// env: LV_FB=/dev/fb0  LV_KBD=/dev/input/event1  LV_SECONDS=<stop after N s, widgets/keypad>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>

#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"

static uint32_t tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static int done;

static void rss_report(const char * when)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    printf("[bench] %s: max RSS %ld KB\n", when, ru.ru_maxrss);
    fflush(stdout);
}

static void bench_end(const lv_demo_benchmark_summary_t * s)
{
    /* the scene fields are SUMS over measurement_cnt samples, totals are sums over valid_scene_cnt
     * scenes (see lv_demo_benchmark_summary_display) */
    int n = s->valid_scene_cnt ? s->valid_scene_cnt : 1;
    printf("[bench] ALL: avg FPS %d, avg CPU %d%%, render %d ms, flush %d ms (%d scenes)\n",
           (int)(s->total_avg_fps / n), (int)(s->total_avg_cpu / n), (int)(s->total_avg_render_time / n),
           (int)(s->total_avg_flush_time / n), (int)s->valid_scene_cnt);
    for(lv_demo_benchmark_scene_dsc_t * d = s->scenes; d->create_cb; d++) {
        uint32_t c = d->measurement_cnt;
        if(!c) continue;
        printf("[bench] %-28s fps %3u  cpu %3u%%  render %3u ms  flush %3u ms\n", d->name,
               (unsigned)(d->fps_avg / c), (unsigned)(d->cpu_avg_usage / c),
               (unsigned)(d->render_avg_time / c), (unsigned)(d->flush_avg_time / c));
    }
    done = 1;
}

int main(int argc, char ** argv)
{
    const char * what = argc > 1 ? argv[1] : "benchmark";
    const char * fb = getenv("LV_FB") ? getenv("LV_FB") : "/dev/fb0";
    const char * kbd = getenv("LV_KBD") ? getenv("LV_KBD") : "/dev/input/event1";
    int seconds = getenv("LV_SECONDS") ? atoi(getenv("LV_SECONDS")) : 0;

    lv_init();
    lv_tick_set_cb(tick_ms);

    lv_display_t * disp = lv_linux_fbdev_create();
    if(!disp) { fprintf(stderr, "no display\n"); return 1; }
    lv_linux_fbdev_set_file(disp, fb);
    printf("[bench] LVGL %d.%d.%d, %s %dx%d, color format %d\n", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR,
           LVGL_VERSION_PATCH, fb, (int)lv_display_get_horizontal_resolution(disp),
           (int)lv_display_get_vertical_resolution(disp), (int)lv_display_get_color_format(disp));

    lv_indev_t * kp = lv_evdev_create(LV_INDEV_TYPE_KEYPAD, kbd);
    if(kp) {
        lv_group_t * g = lv_group_create();
        lv_group_set_default(g);
        lv_indev_set_group(kp, g);
    } else {
        printf("[bench] no keypad on %s\n", kbd);
    }

    if(!strcmp(what, "benchmark")) {
        lv_demo_benchmark_set_end_cb(bench_end);
        lv_demo_benchmark();
    } else if(!strcmp(what, "widgets")) {
        lv_demo_widgets();
    } else if(!strcmp(what, "keypad")) {
        lv_demo_keypad_encoder();
    } else {
        fprintf(stderr, "usage: %s benchmark|widgets|keypad\n", argv[0]);
        return 2;
    }

    uint32_t t0 = tick_ms();
    while(!done) {
        uint32_t idle = lv_timer_handler();
        if(seconds && tick_ms() - t0 > (uint32_t)seconds * 1000u) break;
        usleep((idle > 50 ? 50 : idle) * 1000);
    }
    rss_report("exit");
    return 0;
}
