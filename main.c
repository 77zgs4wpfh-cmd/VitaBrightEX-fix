#include <psp2kern/kernel/cpu.h>
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysroot.h>
#include <psp2kern/kernel/threadmgr.h>
#include <taihen.h>

#include "main.h"
#include "config.h"
#include "lcd/hooks.h"
#include "log.h"
#include "oled/hooks.h"
#include "screen_filter.h"

/* ------------------------------------------------------------------ */
/* Build-time switches for diagnosing the Vita 2000 boot hang          */
/* ------------------------------------------------------------------ */

/* How long the LCD worker waits (ms) before touching display/registry
 * code. Kernel plugins load before the display stack is ready, so doing
 * this work inside module_start() is the prime suspect for the hang.   */
#ifndef VBEX_LCD_DEFER_MS
#define VBEX_LCD_DEFER_MS 5000
#endif

/* Set to 1 to skip the screen filter on LCD entirely. Use this to tell
 * whether the filter or the LCD colour-space code is what hangs.       */
#ifndef VBEX_LCD_SKIP_FILTER
#define VBEX_LCD_SKIP_FILTER 0
#endif

unsigned int sw_version = 0;
int g_is_oled = 0;

static SceUID g_lcd_worker = -1;
static volatile int g_stop = 0;

/* Everything that may touch LCD driver / registry / IFTU state. */
static void lcd_init_all(void) {
    LOG("[LCD] deferred init: config\n");
    config_load();

    LOG("[LCD] deferred init: hooks\n");
    lcd_enable_hooks();

#if !VBEX_LCD_SKIP_FILTER
    LOG("[LCD] deferred init: filter\n");
    screen_filter_load_config();
    screen_filter_apply(0);
#endif
    LOG("[LCD] deferred init: done\n");
}

static int lcd_worker(SceSize args, void *argp) {
    (void)args; (void)argp;

    /* Sleep in short slices so module_stop can interrupt us. */
    for (int waited = 0; waited < VBEX_LCD_DEFER_MS && !g_stop; waited += 100)
        ksceKernelDelayThread(100 * 1000);

    if (!g_stop)
        lcd_init_all();

    return 0;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void *args) {
    (void)argc; (void)args;
    LOG("vitabrightex started...\n");

    sw_version = ksceKernelSysrootGetSystemSwVersion();
    LOG("[OS] version: %08X\n", sw_version);

    /* Boot type indicator 1.
     * See https://wiki.henkaku.xyz/vita/Sysroot#Boot_type_indicator_1
     * Bit 0 set + bit 3 set (mask 0x09) = LCD device                 */
    int is_lcd = *(uint8_t *)(ksceKernelSysrootGetKblParam() + 0xE8) & 9;
    LOG("[OS] isLcd: %d\n", is_lcd);
    g_is_oled = !is_lcd;

    if (is_lcd) {
        /* Do NOT touch the LCD/registry/filter here. Defer to a thread. */
        g_lcd_worker = ksceKernelCreateThread("vbex_lcd_init", lcd_worker,
                                              0x40, 0x2000, 0, 0, NULL);
        if (g_lcd_worker >= 0)
            ksceKernelStartThread(g_lcd_worker, 0, NULL);
        else
            LOG("[LCD] failed to create worker thread: %08X\n", g_lcd_worker);
    } else {
        /* OLED path unchanged. */
        config_load();
        oled_enable_hooks();
        screen_filter_load_config();
        screen_filter_apply(g_is_oled);
    }

    return SCE_KERNEL_START_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Syscall: reload everything from disk (config + LUT + filter)       */
/* ------------------------------------------------------------------ */
int vitabrightReload(void) {
    int state;
    ENTER_SYSCALL(state);

    if (g_is_oled) {
        oled_disable_hooks();
        config_load();
        oled_enable_hooks();
        screen_filter_load_config();
        screen_filter_apply(1);
    } else {
        lcd_disable_hooks();
        config_load();
        lcd_enable_hooks();
#if !VBEX_LCD_SKIP_FILTER
        screen_filter_load_config();
        screen_filter_apply(0);
#endif
    }

    EXIT_SYSCALL(state);
    return 0;
}

int module_stop(SceSize argc, const void *args) {
    (void)argc; (void)args;

    g_stop = 1;
    if (g_lcd_worker >= 0) {
        int ret;
        ksceKernelWaitThreadEnd(g_lcd_worker, &ret, NULL);
        ksceKernelDeleteThread(g_lcd_worker);
        g_lcd_worker = -1;
    }

    /* Restore identity filter before unloading */
    screen_filter_reset(g_is_oled);
    if (g_is_oled)
        oled_disable_hooks();
    else
        lcd_disable_hooks();
    return SCE_KERNEL_STOP_SUCCESS;
}
