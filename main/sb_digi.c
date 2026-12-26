#include <dos.h>
#include <conio.h>
#include <i86.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "types.h"
extern void hmp_midi_irq_tick(void);

#define SB_MAX_VOICES 8
#define SB_BUF_BYTES  512
#define SB_HALF_BYTES 256

typedef struct {
    const ubyte *data;
    int len;
    int pos;
    int vol_l;   /* 0..256 */
    int vol_r;   /* 0..256 */
    int active;
    int soundno;
} sb_voice_t;

static volatile sb_voice_t sb_voices[SB_MAX_VOICES];
static int sb_initialized = 0;
static int sb_port = 0x220;
static int sb_irq  = 5;
static int sb_dma  = 1;
static int sb_dsp_ver = 0;
static int sb_stereo = 0;
static int sb_master_vol = 256; /* 0..256 */

static unsigned short sb_dpmi_sel = 0;
static unsigned long  sb_dma_phys = 0;
static unsigned char *sb_dma_buf  = NULL;
static volatile int   sb_half     = 0;
static volatile int   sb_prime_left = 128;

static void (__interrupt __far *sb_old_isr)(void) = NULL;
static int sb_irq_vec = 0;

static int sb_dsp_reset(int port)
{
    int i;
    outp(port + 0x06, 1);
    for (i = 0; i < 100; i++) inp(port + 0x06);
    outp(port + 0x06, 0);
    for (i = 0; i < 65535; i++) {
        if (inp(port + 0x0E) & 0x80) {
            if (inp(port + 0x0A) == 0xAA)
                return 1;
        }
    }
    return 0;
}

static void sb_dsp_write(ubyte val)
{
    int i;
    for (i = 0; i < 65535; i++) {
        if ((inp(sb_port + 0x0C) & 0x80) == 0) {
            outp(sb_port + 0x0C, val);
            return;
        }
    }
}

static ubyte sb_dsp_read(void)
{
    int i;
    for (i = 0; i < 65535; i++) {
        if (inp(sb_port + 0x0E) & 0x80)
            return (ubyte)inp(sb_port + 0x0A);
    }
    return 0;
}

static int sb_try_cfg_file(int *port, int *irq, int *dma)
{
    FILE *fp = fopen("descent.cfg", "r");
    char line[128];
    int found = 0;
    if (!fp) return 0;
    while (fgets(line, sizeof(line), fp)) {
        unsigned int v;
        if (sscanf(line, "DigiPort=0x%x", &v) == 1 || sscanf(line, "DigiPort=%u", &v) == 1) {
            *port = (int)v; found = 1;
        } else if (sscanf(line, "DigiIrq=%u", &v) == 1) {
            *irq = (int)v; found = 1;
        } else if (sscanf(line, "DigiDma=%u", &v) == 1) {
            *dma = (int)v; found = 1;
        }
    }
    fclose(fp);
    return found;
}

static void sb_parse_blaster_into(int *port, int *irq, int *dma)
{
    char *env = getenv("BLASTER");
    char *p;
    if (!env) return;
    p = env;
    while (*p) {
        if (*p == 'A' || *p == 'a') *port = (int)strtol(p + 1, NULL, 16);
        else if (*p == 'I' || *p == 'i') *irq = atoi(p + 1);
        else if (*p == 'D' || *p == 'd') *dma = atoi(p + 1);
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
}

static void sb_parse_blaster(void)
{
    char *env = getenv("BLASTER");
    char *p;
    if (!env) return;
    p = env;
    while (*p) {
        if (*p == 'A' || *p == 'a') sb_port = (int)strtol(p + 1, NULL, 16);
        else if (*p == 'I' || *p == 'i') sb_irq = atoi(p + 1);
        else if (*p == 'D' || *p == 'd') sb_dma = atoi(p + 1);
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
}

static int sb_alloc_dma_buf(void)
{
    union REGS r;
    unsigned long phys;

    /* Allocate 4096 bytes (256 paragraphs) in conventional memory via DPMI */
    memset(&r, 0, sizeof(r));
    r.w.ax = 0x0100;
    r.w.bx = 256;
    int386(0x31, &r, &r);
    if (r.x.cflag) return 0;

    sb_dpmi_sel = r.w.dx;
    phys = ((unsigned long)r.w.ax) << 4;

    /* Avoid 64KB DMA page boundary crossing */
    if (((phys & 0xFFFFUL) + SB_BUF_BYTES) > 0x10000UL)
        phys += 2048;

    sb_dma_phys = phys;
    sb_dma_buf  = (unsigned char *)phys;
    memset(sb_dma_buf, 128, SB_BUF_BYTES);
    return 1;
}

static void sb_free_dma_buf(void)
{
    union REGS r;
    if (sb_dpmi_sel) {
        memset(&r, 0, sizeof(r));
        r.w.ax = 0x0101;
        r.w.dx = sb_dpmi_sel;
        int386(0x31, &r, &r);
        sb_dpmi_sel = 0;
        sb_dma_buf = NULL;
    }
}

static void sb_mix_half(unsigned char *dst)
{
    int i, v, samples;
    int l, r, s;
    sb_voice_t *vc;

    if (sb_stereo) {
        samples = SB_HALF_BYTES / 2;
        for (i = 0; i < samples; i++) {
            l = 0;
            r = 0;
            for (v = 0; v < SB_MAX_VOICES; v++) {
                vc = (sb_voice_t *)&sb_voices[v];
                if (!vc->active) continue;
                s = (int)vc->data[vc->pos] - 128;
                l += (s * vc->vol_l) >> 8;
                r += (s * vc->vol_r) >> 8;
                vc->pos++;
                if (vc->pos >= vc->len)
                    vc->active = 0;
            }
            l = (l * sb_master_vol) >> 8;
            r = (r * sb_master_vol) >> 8;
            if (sb_prime_left > 0) {
             int p = (sb_prime_left & 1) ? 1 : -1;
             l += p;
             r += p;
             sb_prime_left--;
         }
         if (l < -128) l = -128; else if (l > 127) l = 127;
         if (r < -128) r = -128; else if (r > 127) r = 127;
            dst[i * 2]     = (unsigned char)(l + 128);
            dst[i * 2 + 1] = (unsigned char)(r + 128);
        }
    } else {
        samples = SB_HALF_BYTES;
        for (i = 0; i < samples; i++) {
            l = 0;
            for (v = 0; v < SB_MAX_VOICES; v++) {
                vc = (sb_voice_t *)&sb_voices[v];
                if (!vc->active) continue;
                s = (int)vc->data[vc->pos] - 128;
                l += (s * ((vc->vol_l + vc->vol_r) >> 1)) >> 8;
                vc->pos++;
                if (vc->pos >= vc->len)
                    vc->active = 0;
            }
            l = (l * sb_master_vol) >> 8;
            if (l < -128) l = -128; else if (l > 127) l = 127;
            dst[i] = (unsigned char)(l + 128);
        }
    }
}

static void __interrupt __far sb_irq_handler(void)
{
    inp(sb_port + 0x0E); /* Ack 8-bit SB IRQ */
    sb_mix_half(sb_dma_buf + (sb_half * SB_HALF_BYTES));
    sb_half ^= 1;

    if (sb_irq >= 8)
        outp(0xA0, 0x20);
    outp(0x20, 0x20);

    hmp_midi_irq_tick();
}

int sb_digi_init(void)
{
    static const int dma_page_port[4] = { 0x87, 0x83, 0x81, 0x82 };
    int addr_port, count_port, page_port;
    unsigned int offset, count, blk;
    ubyte mask;

    if (sb_initialized) return 1;
    memset((void *)sb_voices, 0, sizeof(sb_voices));

    {
    int cfg_port = 0x220, cfg_irq = 5, cfg_dma = 1;
    int env_port = -1, env_irq = -1, env_dma = -1;
    int has_cfg = sb_try_cfg_file(&cfg_port, &cfg_irq, &cfg_dma);
    int tried = 0, ok = 0;

    sb_parse_blaster_into(&env_port, &env_irq, &env_dma);

    /* 1. Try descent.cfg settings first */
    if (has_cfg) {
        sb_port = cfg_port;
        sb_irq  = (cfg_irq > 0) ? cfg_irq : 5;
        sb_dma  = (cfg_dma >= 0 && cfg_dma <= 3 && cfg_dma != 2) ? cfg_dma : 1;
        if (sb_dsp_reset(sb_port)) ok = 1;
        tried = 1;
    }

    /* 2. Try SET BLASTER environment settings next */
    if (!ok && (env_port > 0 || env_irq > 0 || env_dma >= 0)) {
        if (env_port > 0) sb_port = env_port;
        if (env_irq  > 0) sb_irq  = env_irq;
        if (env_dma >= 0 && env_dma <= 3 && env_dma != 2) sb_dma = env_dma;
        if (sb_dsp_reset(sb_port)) ok = 1;
        tried = 1;
    }

    /* 3. Fallback to defaults (0x220, IRQ 5, DMA 1) */
    if (!ok) {
        sb_port = 0x220;
        sb_irq  = 5;
        sb_dma  = 1;
        if (sb_dsp_reset(sb_port)) ok = 1;
        tried = 1;
    }

    if (!tried || !ok)
        return 0;
}

    sb_dsp_write(0xE1);
    sb_dsp_ver  = ((int)sb_dsp_read()) << 8;
    sb_dsp_ver |= (int)sb_dsp_read();

    if (!sb_alloc_dma_buf())
        return 0;

    sb_stereo = (sb_dsp_ver >= 0x0300) ? 1 : 0;
    sb_half = 0;

    /* Hook IRQ */
    sb_irq_vec = (sb_irq < 8) ? (0x08 + sb_irq) : (0x70 + (sb_irq - 8));
    _disable();
    sb_old_isr = _dos_getvect(sb_irq_vec);
    _dos_setvect(sb_irq_vec, sb_irq_handler);
    if (sb_irq < 8) {
        mask = (ubyte)inp(0x21);
        outp(0x21, mask & ~(1 << sb_irq));
    } else {
        mask = (ubyte)inp(0xA1);
        outp(0xA1, mask & ~(1 << (sb_irq - 8)));
        mask = (ubyte)inp(0x21);
        outp(0x21, mask & ~(1 << 2));
    }
    _enable();

    /* Program 8-bit DMA controller for auto-init playback */
    addr_port  = sb_dma * 2;
    count_port = sb_dma * 2 + 1;
    page_port  = dma_page_port[sb_dma];
    offset = (unsigned int)(sb_dma_phys & 0xFFFFUL);
    count  = SB_BUF_BYTES - 1;

    outp(0x0A, 0x04 | sb_dma);
    outp(0x0C, 0x00);
    outp(0x0B, 0x58 | sb_dma); /* Auto-init, single mode, read */
    outp(addr_port,  offset & 0xFF);
    outp(addr_port,  (offset >> 8) & 0xFF);
    outp(count_port, count & 0xFF);
    outp(count_port, (count >> 8) & 0xFF);
    outp(page_port,  (sb_dma_phys >> 16) & 0xFF);
    outp(0x0A, sb_dma);

    /* Start DSP playback at 11,025 Hz */
    /* Set SB Pro/SB16 mixer Master (0x22) and Voice (0x04) volume to max */
    outp(sb_port + 0x04, 0x00); outp(sb_port + 0x05, 0x00); /* Reset mixer */
    outp(sb_port + 0x04, 0x22); outp(sb_port + 0x05, 0xFF); /* SB Pro Master */
    outp(sb_port + 0x04, 0x04); outp(sb_port + 0x05, 0xFF); /* SB Pro Voice */
    outp(sb_port + 0x04, 0x30); outp(sb_port + 0x05, 0xF8); /* SB16 Master L */
    outp(sb_port + 0x04, 0x31); outp(sb_port + 0x05, 0xF8); /* SB16 Master R */
    outp(sb_port + 0x04, 0x32); outp(sb_port + 0x05, 0xF8); /* SB16 Voice L */
    outp(sb_port + 0x04, 0x33); outp(sb_port + 0x05, 0xF8); /* SB16 Voice R */
    outp(sb_port + 0x04, 0x26); outp(sb_port + 0x05, 0xFF); /* SB Pro FM */
    outp(sb_port + 0x04, 0x34); outp(sb_port + 0x05, 0xF8); /* SB16 FM L */
    outp(sb_port + 0x04, 0x35); outp(sb_port + 0x05, 0xF8); /* SB16 FM R */
    sb_dsp_write(0xD1); /* Turn speaker on */
    blk = SB_HALF_BYTES - 1;

    if (sb_dsp_ver >= 0x0400) {
        /* SB16: 8-bit unsigned stereo auto-init */
        sb_dsp_write(0x41);
        sb_dsp_write((11025 >> 8) & 0xFF);
        sb_dsp_write(11025 & 0xFF);
        sb_dsp_write(0xC6);
        sb_dsp_write(0x20); /* Stereo, unsigned */
        sb_dsp_write(blk & 0xFF);
        sb_dsp_write((blk >> 8) & 0xFF);
    } else if (sb_dsp_ver >= 0x0300) {
        /* SB Pro / AU8820 DOS: enable stereo in mixer, 22050 byte/s high-speed auto-init */
        outp(sb_port + 0x04, 0x0E);
        outp(sb_port + 0x05, inp(sb_port + 0x05) | 0x02);
        sb_dsp_write(0x40);
        sb_dsp_write(211); /* 256 - 1000000 / 22050 */
        sb_dsp_write(0x48);
        sb_dsp_write(blk & 0xFF);
        sb_dsp_write((blk >> 8) & 0xFF);
        sb_dsp_write(0x90);
    } else {
        /* SB 2.0 mono 11025 Hz */
        sb_dsp_write(0x40);
        sb_dsp_write(165); /* 256 - 1000000 / 11025 */
        sb_dsp_write(0x48);
        sb_dsp_write(blk & 0xFF);
        sb_dsp_write((blk >> 8) & 0xFF);
        sb_dsp_write(0x1C);
    }

    sb_initialized = 1;
    return 1;
}

void sb_digi_close(void)
{
    if (!sb_initialized) return;
    sb_initialized = 0;

    sb_dsp_write(0xD0); /* Halt 8-bit DMA */
    sb_dsp_write(0xD3); /* Speaker off */
    sb_dsp_reset(sb_port);
    outp(0x0A, 0x04 | sb_dma);

    _disable();
    if (sb_old_isr) {
        _dos_setvect(sb_irq_vec, sb_old_isr);
        sb_old_isr = NULL;
    }
    _enable();
    sb_free_dma_buf();
}

void sb_digi_set_master_vol(int vol_0_to_32767)
{
    if (vol_0_to_32767 < 0) vol_0_to_32767 = 0;
    if (vol_0_to_32767 > 32767) vol_0_to_32767 = 32767;
    sb_master_vol = (vol_0_to_32767 >> 7);
}

void sb_digi_stop_all(void)
{
    int i;
    _disable();
    for (i = 0; i < SB_MAX_VOICES; i++)
        sb_voices[i].active = 0;
    _enable();
}

int sb_digi_is_playing(int soundno)
{
    int i;
    for (i = 0; i < SB_MAX_VOICES; i++) {
        if (sb_voices[i].active && sb_voices[i].soundno == soundno)
            return 1;
    }
    return 0;
}

void sb_digi_play(const ubyte *data, int len, int vol_0_to_32767, int pan_0_to_65535, int soundno, int no_dups)
{
    int i, slot = -1, best_pos = -1;
    int vol, vl, vr;

    if (!sb_initialized || !data || len <= 0) return;

    if (no_dups) {
        for (i = 0; i < SB_MAX_VOICES; i++) {
            if (sb_voices[i].active && sb_voices[i].soundno == soundno) {
                slot = i;
                break;
            }
        }
    }

    if (slot < 0) {
        for (i = 0; i < SB_MAX_VOICES; i++) {
            if (!sb_voices[i].active) {
                slot = i;
                break;
            }
            if (sb_voices[i].pos > best_pos) {
                best_pos = sb_voices[i].pos;
                slot = i;
            }
        }
    }

    if (vol_0_to_32767 < 0) vol_0_to_32767 = 0;
    if (vol_0_to_32767 > 32767) vol_0_to_32767 = 32767;
    if (pan_0_to_65535 < 0) pan_0_to_65535 = 0;
    if (pan_0_to_65535 > 65535) pan_0_to_65535 = 65535;

    vol = vol_0_to_32767 >> 7; /* 0..255 */
    vr  = (vol * (pan_0_to_65535 >> 8)) >> 8;
    vl  = (vol * (255 - (pan_0_to_65535 >> 8))) >> 8;

    _disable();
    sb_voices[slot].active  = 0;
    sb_voices[slot].data    = data;
    sb_voices[slot].len     = len;
    sb_voices[slot].pos     = 0;
    sb_voices[slot].vol_l   = vl;
    sb_voices[slot].vol_r   = vr;
    sb_voices[slot].soundno = soundno;
    sb_voices[slot].active  = 1;
    _enable();
}
