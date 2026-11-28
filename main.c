#include <psp2kern/kernel/cpu.h>
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysroot.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/io/fcntl.h>
#include <taihen.h>

#include "main.h"
#include "config.h"
#include "lcd/hooks.h"
#include "log.h"
#include "oled/hooks.h"
#include "screen_filter.h"

/* ------------------------------------------------------------------ */
/* DIAGNOSTIC: independent breadcrumb file, does not use log.c.        */
/* Writes ur0:data/vbex_diag.txt so we can tell whether the plugin     */
/* starts at all and how far it gets.                                  */
/* ------------------------------------------------------------------ */
static void diag_write(const char *s, int n) {
    SceUID fd = ksceIoOpen("ur0:data/vbex_diag.txt",
                           SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 6);
    if (fd < 0) return;
    ksceIoWrite(fd, s, n);
    ksceIoClose(fd);
}

static void diag(const char *msg) {
    int n = 0;
    while (msg[n]) n++;
    diag_write(msg, n);
}

static void diag_hex(const char *label, unsigned v) {
    char buf[64];
    int n = 0;
    while (label[n] && n < 40) { buf[n] = label[n]; n++; }
    buf[n++] = ' '; buf[n++] = '0'; buf[n++] = 'x';
    for (int i = 28; i >= 0; i -= 4) {
        int d = (v >> i) & 0xF;
        buf[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
    }
    buf[n++] = '\n';
    diag_write(buf, n);
}

/* ------------------------------------------------------------------ */
/* Build-time switches                                                 */
/* ------------------------------------------------------------------ */
#ifndef VBEX_LCD_DEFER_MS
#define VBEX_LCD_DEFER_MS 5000
#endif

#ifndef VBEX_LCD_SKIP_FILTER
#define VBEX_LCD_SKIP_FILTER 0
#endif

unsigned int sw_version = 0;
int g_is_oled = 0;

static SceUID g_lcd_worker = -1;
static volatile int g_stop = 0;

static void lcd_init_all(void) {
    diag("worker: config_load\n");
    config_load();

    diag("worker: lcd_enable_hooks\n");
    lcd_enable_hooks();
    diag("worker: hooks done\n");

#if !VBEX_LCD_SKIP_FILTER
    diag("worker: filter\n");
    screen_filter_load_config();
    screen_filter_apply(0);
    diag("worker: filter done\n");
#endif
    diag("worker: ALL DONE\n");
}

static int lcd_worker(SceSize args, void *argp) {
    (void)args; (void)argp;
    diag("worker: started\n");

    for (int waited = 0; waited < VBEX_LCD_DEFER_MS && !g_stop; waited += 100)
        ksceKernelDelayThread(100 * 1000);

    if (!g_stop)
        lcd_init_all();

    return 0;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void *args) {
    (void)argc; (void)args;
    diag("module_start: entered\n");
    LOG("vitabrightex started...\n");

    sw_version = ksceKernelSysrootGetSystemSwVersion();
    LOG("[OS] version: %08X\n", sw_version);
    diag_hex("fw version", sw_version);

    int is_lcd = *(uint8_t *)(ksceKernelSysrootGetKblParam() + 0xE8) & 9;
    LOG("[OS] isLcd: %d\n", is_lcd);
    diag_hex("is_lcd", (unsigned)is_lcd);
    g_is_oled = !is_lcd;

    if (is_lcd) {
        g_lcd_worker = ksceKernelCreateThread("vbex_lcd_init", lcd_worker,
                                              0x40, 0x2000, 0, 0, NULL);
        diag_hex("thread create", (unsigned)g_lcd_worker);
        if (g_lcd_worker >= 0) {
            int r = ksceKernelStartThread(g_lcd_worker, 0, NULL);
            diag_hex("thread start", (unsigned)r);
        }
    } else {
        config_load();
        oled_enable_hooks();
        screen_filter_load_config();
        screen_filter_apply(g_is_oled);
    }

    diag("module_start: returning\n");
    return SCE_KERNEL_START_SUCCESS;
}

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

    screen_filter_reset(g_is_oled);
    if (g_is_oled)
        oled_disable_hooks();
    else
        lcd_disable_hooks();
    return SCE_KERNEL_STOP_SUCCESS;
}
