#include "hooks.h"
#include "lcd_lut.h"
#include "../main.h"
#include "../log.h"
#include "../config.h"
#include "../taihen_extra.h"
#include <stdint.h>
#include <psp2kern/kernel/cpu.h>
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/io/fcntl.h>
#include <taihen.h>

/* Diagnostic build variant (see main.c). Variants 1-2 avoid the
 * SceModulemgrForKernel import used by the offset check. */
#ifndef VBEX_VARIANT
#define VBEX_VARIANT 3
#endif

/* ------------------------------------------------------------------ */
/* NID constants                                                       */
/* ------------------------------------------------------------------ */
#define NID_LCD_GET_BRIGHTNESS     0x3A6D6AC3
#define NID_LCD_SET_BRIGHTNESS     0x581D3A87
#define NID_LCD_GET_COLOR_SPACE    0x17F66722
#define NID_LCD_SET_COLOR_SPACE    0xD40968FB
#define NID_POWER_SET_MAX_BRIGHT   0x77027B6B
#define NID_REGMGR_GET_KEY_INT     0x30977F95
#define NID_REGMGR_SET_KEY_INT     0x23B99BDE

/* [FIX 1] The registry API takes (category, name, value), not (path, value).
 * See docs.vitasdk.org: ksceRegMgrSetKeyInt(const char *category,
 * const char *name, int buf).                                          */
#define REG_DISPLAY_CATEGORY  "/CONFIG/DISPLAY"
#define REG_COLOR_SPACE_NAME  "color_space_mode"
#define REG_RGB_RANGE_NAME    "rgb_range_mode"

/* ------------------------------------------------------------------ */
/* Default brightness table (17 levels)                                */
/* ------------------------------------------------------------------ */
static const uint8_t lcd_brightness_default[LCD_LUT_LEVELS] = {
    1, 3, 5, 8, 13, 20, 29, 41, 57, 76, 95, 116, 137, 161, 190, 220, 255
};

static uint8_t lcd_brightness_values[LCD_LUT_LEVELS];

/* ------------------------------------------------------------------ */
/* Hook handles                                                        */
/* ------------------------------------------------------------------ */
static SceUID lcd_table_inject          = -1;
static SceUID lcd_set_brightness_hook   = -1;
static SceUID power_set_max_bright_hook = -1;

static tai_hook_ref_t lcd_set_brightness_ref   = -1;
static tai_hook_ref_t power_set_max_bright_ref = 0;

static int (*ksceLcdGetBrightness)(void)                     = NULL;
static int (*ksceLcdSetBrightness)(unsigned int brightness)  = NULL;
static int (*ksceLcdSetDisplayColorSpaceMode)(int mode)      = NULL;
/* [FIX 1] correct prototypes */
static int (*ksceRegMgrGetKeyInt)(const char *category, const char *name, int *val) = NULL;
static int (*ksceRegMgrSetKeyInt)(const char *category, const char *name, int val)  = NULL;

static int g_lcd_hooks_active = 0;
/* [FIX 5] LUT is loaded from disk once per (re)load, not on every enable,
 * so values pushed by the editor are not overwritten.                  */
static int g_lut_loaded = 0;

/* ------------------------------------------------------------------ */
/* Brightness index helpers                                            */
/* ------------------------------------------------------------------ */
static int lcd_brightness_to_index(unsigned int brightness) {
    if (brightness == 0) return 16;  /* off / minimum */
    int best_idx = 0;
    unsigned int best_dist = 0xFFFFFFFFu;
    for (int i = 0; i < LCD_LUT_LEVELS; i++) {
        unsigned int expected = ((unsigned int)lcd_brightness_values[i] * 65535u) / 255u;
        unsigned int dist = (brightness > expected)
                            ? (brightness - expected)
                            : (expected - brightness);
        if (dist < best_dist) { best_dist = dist; best_idx = i; }
    }
    return best_idx;
}

/* ------------------------------------------------------------------ */
/* LCD brightness LUT file loader                                      */
/* Format: one decimal value per line (0-255), 17 lines, # = comment. */
/*                                                                     */
/* [FIX 4] The old parser split any line longer than 15 characters     */
/* into several "lines". The tail of a long comment then parsed as     */
/* the number 0, which filled the table with zeros (backlight off).    */
/* This version ignores over-long lines entirely, ignores any line     */
/* that does not start with a digit, accepts a last line with no       */
/* newline, and only commits the result if all 17 values were read.    */
/* ------------------------------------------------------------------ */
static int lcd_parse_lut_file(const char *path, uint8_t out[LCD_LUT_LEVELS]) {
    uint8_t tmp[LCD_LUT_LEVELS];

    SceUID fd = ksceIoOpen(path, SCE_O_RDONLY, 6);
    if (fd < 0) return fd;

    int count = 0;
    char line[16];
    int li = 0;
    int skip = 0;   /* current line is over-long: ignore the rest of it */
    int eof = 0;

    while (count < LCD_LUT_LEVELS && !eof) {
        char c;
        int r = ksceIoRead(fd, &c, 1);
        if (r <= 0) { eof = 1; c = '\n'; }   /* flush a final unterminated line */

        if (c == '\r') continue;

        if (c != '\n') {
            if (skip) continue;
            if (li == 0 && (c == ' ' || c == '\t')) continue;  /* leading blanks */
            if (li < (int)sizeof(line) - 1) line[li++] = c;
            else skip = 1;
            continue;
        }

        /* End of line */
        line[li] = '\0';
        int ok = (!skip && li > 0 && line[0] >= '0' && line[0] <= '9');
        li = 0;
        skip = 0;
        if (!ok) continue;   /* comment, blank, or garbage */

        int val = 0;
        for (int i = 0; line[i] >= '0' && line[i] <= '9'; i++) {
            val = val * 10 + (line[i] - '0');
            if (val > 255) val = 255;
        }
        tmp[count++] = (uint8_t)val;
    }

    ksceIoClose(fd);

    if (count < LCD_LUT_LEVELS) {
        LOG("[LCD] LUT file incomplete: %d/%d\n", count, LCD_LUT_LEVELS);
        return -1;
    }

    int max = 0;
    for (int i = 0; i < LCD_LUT_LEVELS; i++)
        if (tmp[i] > max) max = tmp[i];
    if (max == 0) {
        LOG("[LCD] LUT file rejected: all zeros\n");
        return -1;
    }

    for (int i = 0; i < LCD_LUT_LEVELS; i++)
        out[i] = tmp[i];

    LOG("[LCD] LUT loaded from %s\n", path);
    return 0;
}

static void lcd_load_lut(void) {
    for (int i = 0; i < LCD_LUT_LEVELS; i++)
        lcd_brightness_values[i] = lcd_brightness_default[i];

    int r = lcd_parse_lut_file(LCD_LUT_FILE1, lcd_brightness_values);
    if (r < 0) lcd_parse_lut_file(LCD_LUT_FILE2, lcd_brightness_values);
    g_lut_loaded = 1;
}

/* ------------------------------------------------------------------ */
/* IPS / colour enhancement                                            */
/* ------------------------------------------------------------------ */

static void lcd_apply_color_enhancement(void) {
    int do_csm   = g_config.lcd_color_space_mode;
    int do_rgb   = g_config.lcd_rgb_range_mode;
    /* lcd_saturation_boost is an alias for lcd_ips_enhance */
    int do_live  = g_config.lcd_ips_enhance || g_config.lcd_saturation_boost;

    if (!do_csm && !do_rgb && !do_live) return;

    if (ksceRegMgrSetKeyInt != NULL) {
        int ret;
        if (do_csm) {
            /* [FIX 1] category + name + value */
            ret = ksceRegMgrSetKeyInt(REG_DISPLAY_CATEGORY, REG_COLOR_SPACE_NAME, 1);
            LOG("[LCD] color_space_mode = 1: 0x%08X\n", ret);
        }
        if (do_rgb) {
            ret = ksceRegMgrSetKeyInt(REG_DISPLAY_CATEGORY, REG_RGB_RANGE_NAME, 1);
            LOG("[LCD] rgb_range_mode = 1: 0x%08X\n", ret);
        }
    } else {
        LOG("[LCD] SceRegMgr unavailable\n");
    }

    if (do_live && ksceLcdSetDisplayColorSpaceMode != NULL) {
        int mode = do_csm ? 1 : 0;
        int ret = ksceLcdSetDisplayColorSpaceMode(mode);
        LOG("[LCD] SetDisplayColorSpaceMode(%d): 0x%08X\n", mode, ret);
    }
}

/* ------------------------------------------------------------------ */
/* [FIX 3] Sanity check for the hardcoded SceLcd table offset.         */
/*                                                                     */
/* The offsets below are fixed per firmware and are NOT resolved by    */
/* NID, so a wrong offset on an untested firmware would overwrite      */
/* unrelated SceLcd code/data. Before injecting we check that the      */
/* offset lies inside segment 0 and that the 17 bytes there look like  */
/* a brightness table (non-decreasing). If not, injection is skipped.  */
/* ------------------------------------------------------------------ */
/* Resolved at runtime instead of linking SceModulemgrForKernel: an
 * unresolvable import makes the Vita silently refuse to load the whole
 * plugin. If the lookup fails we simply skip the check (and the
 * injection).                                                         */
#define NID_KERNEL_GET_MODULE_INFO 0xD269F915
static int (*p_GetModuleInfo)(SceUID pid, SceUID modid, SceKernelModuleInfo *info) = NULL;

static int lcd_table_offset_plausible(SceUID modid, uint32_t off) {
    if (p_GetModuleInfo == NULL) {
        int r = module_get_export_func(KERNEL_PID, "SceKernelModulemgr", TAI_ANY_LIBRARY,
            NID_KERNEL_GET_MODULE_INFO, (uintptr_t *)&p_GetModuleInfo);
        LOG("[LCD] GetModuleInfo lookup: 0x%08X -> %p\n", r, p_GetModuleInfo);
    }
    if (p_GetModuleInfo == NULL) {
        LOG("[LCD] module info unavailable, skipping offset check\n");
        return 0;
    }

    SceKernelModuleInfo mi;
    mi.size = sizeof(mi);
    int ret = p_GetModuleInfo(KERNEL_PID, modid, &mi);
    if (ret < 0) {
        LOG("[LCD] GetModuleInfo failed: 0x%08X\n", ret);
        return 0;
    }

    if (mi.segments[0].vaddr == NULL ||
        (uint32_t)off + LCD_LUT_LEVELS > (uint32_t)mi.segments[0].memsz) {
        LOG("[LCD] table offset 0x%X outside segment 0 (memsz 0x%X)\n",
            off, (unsigned)mi.segments[0].memsz);
        return 0;
    }

    const uint8_t *p = (const uint8_t *)mi.segments[0].vaddr + off;
    for (int i = 0; i < LCD_LUT_LEVELS; i++)
        LOG("[LCD] stock[%d] = %u\n", i, p[i]);

    for (int i = 1; i < LCD_LUT_LEVELS; i++) {
        if (p[i] < p[i - 1]) {
            LOG("[LCD] data at offset 0x%X is not a monotonic table\n", off);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Hooks                                                               */
/* ------------------------------------------------------------------ */

int hook_ksceLcdSetBrightness(unsigned int brightness) {
    if (brightness != 1)
        return TAI_CONTINUE(int, lcd_set_brightness_ref, brightness);

    /* Inactivity dim: only allow if the current level is above idx 4 */
    if (ksceLcdGetBrightness == NULL)
        return TAI_CONTINUE(int, lcd_set_brightness_ref, brightness);

    unsigned int old_brightness = (unsigned int)ksceLcdGetBrightness();
    int old_index = lcd_brightness_to_index(old_brightness);

    if (old_index > 4)
        return TAI_CONTINUE(int, lcd_set_brightness_ref, brightness);

    /* Already very dim: keep current to avoid raising brightness */
    return TAI_CONTINUE(int, lcd_set_brightness_ref, old_brightness);
}

int hook_kscePowerSetDisplayMaxBrightnessForLcd(int limit) {
    (void)limit;
    if (power_set_max_bright_ref == 0) return 0;
    return TAI_CONTINUE(int, power_set_max_bright_ref, 0x10000);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void lcd_enable_hooks(void) {
    if (g_lcd_hooks_active) return;

    if (!g_lut_loaded)
        lcd_load_lut();

    tai_module_info_t info;
    info.size = sizeof(tai_module_info_t);
    int ret = taiGetModuleInfoForKernel(KERNEL_PID, "SceLcd", &info);
    LOG("[LCD] SceLcd modinfo: 0x%08X  modid=0x%08X\n", ret, info.modid);
    if (ret < 0) { LOG("[LCD] SceLcd not found\n"); return; }

    ret = module_get_export_func(KERNEL_PID, "SceLcd", TAI_ANY_LIBRARY,
        NID_LCD_GET_BRIGHTNESS, (uintptr_t *)&ksceLcdGetBrightness);
    LOG("[LCD] GetBrightness: 0x%08X -> %p\n", ret, ksceLcdGetBrightness);

    ret = module_get_export_func(KERNEL_PID, "SceLcd", TAI_ANY_LIBRARY,
        NID_LCD_SET_BRIGHTNESS, (uintptr_t *)&ksceLcdSetBrightness);
    LOG("[LCD] SetBrightness: 0x%08X -> %p\n", ret, ksceLcdSetBrightness);

    ret = module_get_export_func(KERNEL_PID, "SceLcd", TAI_ANY_LIBRARY,
        NID_LCD_SET_COLOR_SPACE, (uintptr_t *)&ksceLcdSetDisplayColorSpaceMode);
    LOG("[LCD] SetColorSpace: 0x%08X -> %p\n", ret, ksceLcdSetDisplayColorSpaceMode);

    if (ksceLcdGetBrightness == NULL || ksceLcdSetBrightness == NULL) {
        LOG("[LCD] Critical NID resolution failed\n"); return;
    }

    /* SceRegMgr for registry colour tweaks */
    tai_module_info_t reginfo;
    reginfo.size = sizeof(tai_module_info_t);
    if (taiGetModuleInfoForKernel(KERNEL_PID, "SceRegMgr", &reginfo) >= 0) {
        module_get_export_func(KERNEL_PID, "SceRegMgr", TAI_ANY_LIBRARY,
            NID_REGMGR_SET_KEY_INT, (uintptr_t *)&ksceRegMgrSetKeyInt);
        module_get_export_func(KERNEL_PID, "SceRegMgr", TAI_ANY_LIBRARY,
            NID_REGMGR_GET_KEY_INT, (uintptr_t *)&ksceRegMgrGetKeyInt);
        LOG("[LCD] SceRegMgr set=%p get=%p\n", ksceRegMgrSetKeyInt, ksceRegMgrGetKeyInt);
    } else {
        LOG("[LCD] SceRegMgr not found\n");
    }

    lcd_apply_color_enhancement();

    /* Versioned offsets (NOT NID based, despite the README). */
    uint32_t table_off;
    switch (sw_version >> 16) {
    case 0x360:
        table_off = 0x1B00;
        break;
    case 0x365: case 0x367: case 0x368: case 0x369: case 0x370:
    case 0x371: case 0x372: case 0x373: case 0x374:
    default:
        table_off = 0x1B48;
        break;
    }
    LOG("[LCD] Table offset 0x%08X for fw 0x%08X\n", table_off, sw_version);

    /* [FIX 3] only inject if the offset looks right for this firmware */
    if (lcd_table_offset_plausible(info.modid, table_off)) {
        lcd_table_inject = taiInjectDataForKernel(KERNEL_PID, info.modid, 0,
                                                  table_off,
                                                  lcd_brightness_values,
                                                  sizeof(lcd_brightness_values));
        LOG("[LCD] taiInjectData: 0x%08X\n", lcd_table_inject);
    } else {
        LOG("[LCD] table injection skipped (unverified offset)\n");
    }

    /* [FIX 2] The old code called SetBrightness(GetBrightness()) blindly.
     * Before the panel has finished initialising GetBrightness() can be 0,
     * which turns the backlight off (black screen). Only re-apply a
     * non-zero value.                                                   */
    {
        int cur = ksceLcdGetBrightness();
        if (cur > 0) {
            int r = ksceLcdSetBrightness((unsigned int)cur);
            LOG("[LCD] re-apply brightness %d: 0x%08X\n", cur, r);
        } else {
            LOG("[LCD] brightness %d, not re-applying\n", cur);
        }
    }

    lcd_set_brightness_hook = taiHookFunctionExportForKernel(KERNEL_PID,
        &lcd_set_brightness_ref, "SceLcd", TAI_ANY_LIBRARY,
        NID_LCD_SET_BRIGHTNESS, hook_ksceLcdSetBrightness);
    LOG("[LCD] SetBrightness hook: 0x%08X\n", lcd_set_brightness_hook);

    power_set_max_bright_hook = taiHookFunctionExportForKernel(KERNEL_PID,
        &power_set_max_bright_ref, "ScePower", TAI_ANY_LIBRARY,
        NID_POWER_SET_MAX_BRIGHT, hook_kscePowerSetDisplayMaxBrightnessForLcd);
    LOG("[LCD] PowerMaxBright hook: 0x%08X\n", power_set_max_bright_hook);

    g_lcd_hooks_active = 1;
}

static void lcd_disable_hooks_internal(void) {
    ksceLcdGetBrightness = NULL;  /* NULL out before releasing hook */

    if (lcd_table_inject >= 0) {
        taiInjectReleaseForKernel(lcd_table_inject);
        lcd_table_inject = -1;
    }
    if (lcd_set_brightness_hook >= 0) {
        taiHookReleaseForKernel(lcd_set_brightness_hook, lcd_set_brightness_ref);
        lcd_set_brightness_hook = -1;
    }
    if (power_set_max_bright_hook >= 0) {
        taiHookReleaseForKernel(power_set_max_bright_hook, power_set_max_bright_ref);
        power_set_max_bright_hook = -1;
        power_set_max_bright_ref  = 0;
    }
    g_lcd_hooks_active = 0;
}

void lcd_disable_hooks(void) {
    lcd_disable_hooks_internal();
    /* A normal disable/enable cycle (reload) re-reads the LUT from disk. */
    g_lut_loaded = 0;
}

/* ------------------------------------------------------------------ */
/* Syscall exports                                                     */
/* ------------------------------------------------------------------ */

int vitabrightLcdGetBrightnessValues(uint8_t out[LCD_LUT_LEVELS]) {
    int state;
    ENTER_SYSCALL(state);
    ksceKernelMemcpyKernelToUser((void *)out, lcd_brightness_values,
                                 LCD_LUT_LEVELS * sizeof(uint8_t));
    EXIT_SYSCALL(state);
    return 0;
}

int vitabrightLcdSetBrightnessValues(uint8_t in[LCD_LUT_LEVELS]) {
    int state;
    ENTER_SYSCALL(state);

    lcd_disable_hooks_internal();
    ksceKernelMemcpyUserToKernel(lcd_brightness_values, (const void *)in,
                                 LCD_LUT_LEVELS * sizeof(uint8_t));
    /* [FIX 5] keep the values we just received; do not reload from disk */
    g_lut_loaded = 1;
    lcd_enable_hooks();

    EXIT_SYSCALL(state);
    return 0;
}

int vitabrightLcdReapplyColor(void) {
    int state;
    ENTER_SYSCALL(state);
    lcd_apply_color_enhancement();
    EXIT_SYSCALL(state);
    return 0;
}
