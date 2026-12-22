#include <conio.h>
#include <i86.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "types.h"
#include "cfile.h"

#define HMP_MAX_TRACKS 32
#define OPL_BASE_PORT  0x388
#define OPL_NUM_VOICES 18

typedef struct {
    ubyte m_ave, c_ave;   /* 0x20: AM/VIB/EGT/KSR/MULT */
    ubyte m_ksl, c_ksl;   /* 0x40: KSL/TL */
    ubyte m_ad,  c_ad;    /* 0x60: AR/DR */
    ubyte m_sr,  c_sr;    /* 0x80: SL/RR */
    ubyte m_ws,  c_ws;    /* 0xE0: Waveform */
    ubyte fb_conn;        /* 0xC0: Feedback/Connection (0x30 added for OPL3 L+R) */
} opl_patch_t;

typedef struct {
    int active;
    int midi_ch;
    int note;
    int vel;
    unsigned long age;
    ubyte c_ksl_base;
    ubyte fb_conn;
    int is_additive;
    ubyte m_ksl_base;
    ubyte b0_val;
} opl_voice_t;

typedef struct {
    const ubyte *start;
    const ubyte *ptr;
    const ubyte *end;
    unsigned long next_tick;
    int finished;
} hmp_track_t;

/* Operator offsets for the 9 channels in each OPL3 bank */
static const ubyte opl_op1[9] = { 0x00, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x10, 0x11, 0x12 };
static const ubyte opl_op2[9] = { 0x03, 0x04, 0x05, 0x0B, 0x0C, 0x0D, 0x13, 0x14, 0x15 };

/* F-numbers for C..B */
static const unsigned short opl_fnum[12] = {
    345, 365, 387, 410, 435, 460, 488, 517, 547, 580, 615, 651
};

/* Compact GM instrument bank (10 core timbres mapped across GM 0..127) */
static const opl_patch_t gm_patches[10] = {
    /* 0: Piano / Keys */
    { 0x01, 0x01, 0x16, 0x00, 0xF2, 0xF2, 0x74, 0x75, 0x00, 0x00, 0x04 },
    /* 1: Organ / Pad */
    { 0x21, 0x21, 0x14, 0x00, 0xA1, 0xA1, 0x24, 0x24, 0x00, 0x00, 0x06 },
    /* 2: Clean Guitar / Pluck */
    { 0x01, 0x01, 0x12, 0x00, 0xF4, 0xF3, 0x55, 0x55, 0x01, 0x00, 0x08 },
    /* 3: Overdrive / Distortion Guitar */
    { 0x21, 0x21, 0x0A, 0x00, 0xF2, 0xF1, 0x14, 0x25, 0x01, 0x01, 0x0E },
    /* 4: Synth / Electric Bass */
    { 0x21, 0x20, 0x10, 0x00, 0xF4, 0xF3, 0x35, 0x36, 0x01, 0x00, 0x0A },
    /* 5: Strings / Ensemble */
    { 0x21, 0x21, 0x18, 0x00, 0x61, 0x51, 0x23, 0x23, 0x00, 0x00, 0x04 },
    /* 6: Brass / Synth Brass */
    { 0x21, 0x21, 0x0E, 0x00, 0x92, 0xA1, 0x24, 0x25, 0x01, 0x00, 0x0C },
    /* 7: Synth Lead (Saw/Square) */
    { 0x21, 0x21, 0x0C, 0x00, 0xF2, 0xF1, 0x25, 0x25, 0x02, 0x01, 0x0C },
    /* 8: Kick / Tom Percussion */
    { 0x00, 0x00, 0x08, 0x00, 0xF8, 0xF6, 0xF8, 0xF7, 0x00, 0x00, 0x0E },
    /* 9: Snare / Hi-Hat Percussion */
    { 0x07, 0x0F, 0x00, 0x00, 0xFA, 0xF9, 0xF8, 0xF8, 0x03, 0x03, 0x0E }
};


static opl_patch_t bnk_melodic[128];
static opl_patch_t bnk_drum[128];
static ubyte bnk_drum_note[128];
static int bnk_melodic_loaded = 0;
static int bnk_drum_loaded = 0;

static int opl_port = OPL_BASE_PORT;
static int mpu_port = 0x330;
static int midi_use_mpu = 0;
static int opl_ready = 0;
static opl_voice_t opl_voices[OPL_NUM_VOICES];
static unsigned long opl_age_counter = 1;
static int opl_rr_cursor = 0;
static ubyte midi_ch_prog[16];
static ubyte midi_ch_vol[16];
static ubyte midi_ch_expr[16];
static ubyte midi_ch_pan[16];
static int   midi_ch_bend[16];

static ubyte *hmp_buf = NULL;
static hmp_track_t hmp_tracks[HMP_MAX_TRACKS];
static int hmp_num_tracks = 0;
static int hmp_loop = 0;
static volatile int hmp_playing = 0;
static volatile int hmp_busy = 0;
static unsigned long hmp_cur_tick = 0;
static unsigned long hmp_frac_acc = 0;
static int hmp_tempo_tps = 120;
static int hmp_volume = 127;

static void opl_write(int bank, ubyte reg, ubyte val)
{
    int base = opl_port + (bank ? 2 : 0);
    int i;
    outp(base, reg);
    for (i = 0; i < 2; i++) inp(opl_port);
    outp(base + 1, val);
    for (i = 0; i < 6; i++) inp(opl_port);
}

static void opl_reset(void)
{
    int i;
    /* Enable OPL3 mode */
    opl_write(1, 0x05, 0x01);
    opl_write(1, 0x04, 0x00); /* All 18 2-op voices */
    opl_write(0, 0x01, 0x20); /* Enable waveform select */
    opl_write(0, 0x08, 0x00);
    opl_write(0, 0xBD, 0x00);

    for (i = 0x20; i <= 0xF5; i++) {
        opl_write(0, (ubyte)i, 0x00);
        opl_write(1, (ubyte)i, 0x00);
    }
    for (i = 0; i < 9; i++) {
        opl_write(0, (ubyte)(0x40 + opl_op1[i]), 0x3F);
        opl_write(0, (ubyte)(0x40 + opl_op2[i]), 0x3F);
        opl_write(1, (ubyte)(0x40 + opl_op1[i]), 0x3F);
        opl_write(1, (ubyte)(0x40 + opl_op2[i]), 0x3F);
    }
    memset(opl_voices, 0, sizeof(opl_voices));
}

static const opl_patch_t *opl_select_patch(int ch, int note)
{
    int prog;
    if (ch == 9) {
        if (bnk_drum_loaded)
            return &bnk_drum[note & 127];
        /* Fallback Channel 10 percussion */
        if (note == 35 || note == 36 || (note >= 41 && note <= 48))
            return &gm_patches[8]; /* Kick / Tom */
        return &gm_patches[9];     /* Snare / Hat / Cymbal */
    }
    prog = midi_ch_prog[ch & 15];
    if (bnk_melodic_loaded)
        return &bnk_melodic[prog & 127];
    if (prog <= 15) return &gm_patches[0];      /* Piano / Chromatic */
    if (prog <= 23) return &gm_patches[1];      /* Organ */
    if (prog <= 27) return &gm_patches[2];      /* Clean Guitar */
    if (prog <= 31) return &gm_patches[3];      /* Distortion Guitar */
    if (prog <= 39) return &gm_patches[4];      /* Bass */
    if (prog <= 55) return &gm_patches[5];      /* Strings / Ensemble */
    if (prog <= 79) return &gm_patches[6];      /* Brass / Reed / Pipe */
    if (prog <= 87) return &gm_patches[7];      /* Synth Lead */
    return &gm_patches[1];                      /* Synth Pad / FX */
}

/* Logarithmic MIDI (0..127) -> OPL3 TL attenuation (63..0) */
static const ubyte opl_vol_table[128] = {
    63, 48, 44, 40, 38, 36, 34, 32, 30, 29, 28, 27, 26, 25, 24, 23,
    22, 22, 21, 20, 20, 19, 19, 18, 18, 17, 17, 16, 16, 16, 15, 15,
    14, 14, 14, 13, 13, 13, 12, 12, 12, 12, 11, 11, 11, 11, 10, 10,
    10, 10,  9,  9,  9,  9,  8,  8,  8,  8,  8,  7,  7,  7,  7,  7,
     6,  6,  6,  6,  6,  6,  5,  5,  5,  5,  5,  5,  5,  4,  4,  4,
     4,  4,  4,  4,  4,  3,  3,  3,  3,  3,  3,  3,  3,  3,  2,  2,
     2,  2,  2,  2,  2,  2,  2,  2,  2,  1,  1,  1,  1,  1,  1,  1,
     1,  1,  1,  1,  1,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0
};

static void opl_set_voice_vol(int v)
{
    int bank = v / 9;
    int slot = v % 9;
    int ch = opl_voices[v].midi_ch;
    long vol;
    int atten, tl;

    vol = (long)opl_voices[v].vel * (long)midi_ch_vol[ch] / 127L;
    vol = vol * (long)midi_ch_expr[ch] / 127L;
    vol = vol * (long)hmp_volume / 127L; /* 0..127 */
    if (vol < 0) vol = 0;
    if (vol > 127) vol = 127;

    atten = 2 + (int)opl_vol_table[vol];
    tl = (opl_voices[v].c_ksl_base & 0x3F) + atten;
    if (tl > 63) tl = 63;
    opl_write(bank, (ubyte)(0x40 + opl_op2[slot]), (ubyte)((opl_voices[v].c_ksl_base & 0xC0) | tl));

    if (opl_voices[v].is_additive) {
        tl = (opl_voices[v].m_ksl_base & 0x3F) + atten;
        if (tl > 63) tl = 63;
        opl_write(bank, (ubyte)(0x40 + opl_op1[slot]), (ubyte)((opl_voices[v].m_ksl_base & 0xC0) | tl));
    }
}

static void opl_note_off(int ch, int note)
{
    int v, bank, slot;
    for (v = 0; v < OPL_NUM_VOICES; v++) {
        if (opl_voices[v].active && opl_voices[v].midi_ch == ch && opl_voices[v].note == note) {
            if (ch != 9) {
                bank = v / 9;
                slot = v % 9;
                opl_write(bank, (ubyte)(0xB0 + slot), (ubyte)(opl_voices[v].b0_val & ~0x20));
            }
            opl_voices[v].active = 0;
        }
    }
}

static ubyte opl_pan_bits(int ch)
{
    int pan = midi_ch_pan[ch & 15];
    if (pan < 24) return 0x10; /* Left */
    if (pan > 104) return 0x20; /* Right */
    return 0x30;               /* Center (L+R) */
}

static void opl_update_voice_pitch(int v)
{
    int bank = v / 9;
    int slot = v % 9;
    int ch = opl_voices[v].midi_ch;
    int play_note = opl_voices[v].note;
    int oct, semi, bend;
    long fnum;

    if (ch == 9) {
        if (bnk_drum_loaded && bnk_drum_note[play_note & 127] > 0)
            play_note = bnk_drum_note[play_note & 127];
        else
            play_note = (play_note == 35 || play_note == 36) ? 28 : 52;
    }

    oct = (play_note / 12) - 1;
    semi = play_note % 12;
    if (oct < 0) oct = 0;
    if (oct > 7) oct = 7;

    fnum = (long)opl_fnum[semi];
    bend = (ch == 9) ? 0 : midi_ch_bend[ch & 15]; /* -8192..+8191 (~+-2 semitones) */
    if (bend != 0) {
        fnum += (fnum * (long)bend) / 66800L;
        while (fnum >= 1024 && oct < 7) { fnum >>= 1; oct++; }
        while (fnum < 256 && oct > 0)   { fnum <<= 1; oct--; }
        if (fnum > 1023) fnum = 1023;
        if (fnum < 1) fnum = 1;
    }

    opl_voices[v].b0_val = (ubyte)(0x20 | ((oct & 7) << 2) | ((fnum >> 8) & 3));
    opl_write(bank, (ubyte)(0xA0 + slot), (ubyte)(fnum & 0xFF));
    opl_write(bank, (ubyte)(0xB0 + slot), opl_voices[v].b0_val);
}

static void opl_note_on(int ch, int note, int vel)
{
    int v, best = 0;
    unsigned long oldest = 0xFFFFFFFFUL;
    int bank, slot, oct, semi, play_note;
    unsigned short fnum;
    const opl_patch_t *p;

    if (vel == 0) {
        opl_note_off(ch, note);
        return;
    }

    /* Reuse same (ch, note), otherwise find free voice or steal oldest */
    best = -1;
    for (v = 0; v < OPL_NUM_VOICES; v++) {
        if (opl_voices[v].active && opl_voices[v].midi_ch == ch && opl_voices[v].note == note) {
            best = v;
            break;
        }
    }
    if (best < 0) {
        int idx;
        best = opl_rr_cursor;
        for (v = 0; v < OPL_NUM_VOICES; v++) {
            idx = (opl_rr_cursor + v) % OPL_NUM_VOICES;
            if (!opl_voices[idx].active) {
                best = idx;
                opl_rr_cursor = (idx + 1) % OPL_NUM_VOICES;
                break;
            }
            if (opl_voices[idx].age < oldest) {
                oldest = opl_voices[idx].age;
                best = idx;
            }
        }
    }

    bank = best / 9;
    slot = best % 9;
    p = opl_select_patch(ch, note);

    /* Key off before reprogramming */
    opl_write(bank, (ubyte)(0xB0 + slot), 0x00);

    opl_write(bank, (ubyte)(0x20 + opl_op1[slot]), p->m_ave);
    opl_write(bank, (ubyte)(0x20 + opl_op2[slot]), p->c_ave);
    opl_write(bank, (ubyte)(0x40 + opl_op1[slot]), p->m_ksl);
    opl_write(bank, (ubyte)(0x60 + opl_op1[slot]), p->m_ad);
    opl_write(bank, (ubyte)(0x60 + opl_op2[slot]), p->c_ad);
    opl_write(bank, (ubyte)(0x80 + opl_op1[slot]), p->m_sr);
    opl_write(bank, (ubyte)(0x80 + opl_op2[slot]), p->c_sr);
    opl_write(bank, (ubyte)(0xE0 + opl_op1[slot]), p->m_ws);
    opl_write(bank, (ubyte)(0xE0 + opl_op2[slot]), p->c_ws);
    opl_write(bank, (ubyte)(0xC0 + slot), (ubyte)(p->fb_conn | opl_pan_bits(ch)));

    opl_voices[best].active      = 1;
    opl_voices[best].midi_ch     = ch;
    opl_voices[best].note        = note;
    opl_voices[best].vel         = vel;
    opl_voices[best].age         = opl_age_counter++;
    opl_voices[best].m_ksl_base  = p->m_ksl;
    opl_voices[best].c_ksl_base  = p->c_ksl;
    opl_voices[best].fb_conn     = p->fb_conn;
    opl_voices[best].is_additive = (p->fb_conn & 1);

    opl_set_voice_vol(best);

    opl_update_voice_pitch(best);
}

static void opl_all_notes_off(void)
{
    int v;
    if (!opl_ready) return;
    for (v = 0; v < OPL_NUM_VOICES; v++) {
        opl_write(v / 9, (ubyte)(0xB0 + (v % 9)), 0x00);
        opl_voices[v].active = 0;
    }
}

static void bnk_convert_timbre(const ubyte *t, opl_patch_t *out)
{
    const ubyte *m = t + 2;   /* Modulator (13 bytes) */
    const ubyte *c = t + 15;  /* Carrier   (13 bytes) */

    out->m_ave = (ubyte)(((m[9] & 1) << 7) | ((m[10] & 1) << 6) | ((m[5] & 1) << 5) | ((m[11] & 1) << 4) | (m[1] & 15));
    out->c_ave = (ubyte)(((c[9] & 1) << 7) | ((c[10] & 1) << 6) | ((c[5] & 1) << 5) | ((c[11] & 1) << 4) | (c[1] & 15));
    out->m_ksl = (ubyte)(((m[0] & 3) << 6) | (m[8] & 63));
    out->c_ksl = (ubyte)(((c[0] & 3) << 6) | (c[8] & 63));
    out->m_ad  = (ubyte)(((m[3] & 15) << 4) | (m[6] & 15));
    out->c_ad  = (ubyte)(((c[3] & 15) << 4) | (c[6] & 15));
    out->m_sr  = (ubyte)(((m[4] & 15) << 4) | (m[7] & 15));
    out->c_sr  = (ubyte)(((c[4] & 15) << 4) | (c[7] & 15));
    out->m_ws  = (ubyte)(t[28] & 7);
    out->c_ws  = (ubyte)(t[29] & 7);
    /* AdLib BNK: m[12] == 0 means Additive (OPL CNT=1), m[12] == 1 means FM (OPL CNT=0) */
    out->fb_conn = (ubyte)(((m[2] & 7) << 1) | (m[12] & 1));
}

static int bnk_load_file(const char *filename, opl_patch_t *dst, ubyte *drum_notes)
{
    CFILE *fp;
    int flen, i, count;
    ubyte *buf;
    unsigned long off_names, off_data;

    if (!filename || !filename[0]) return 0;
    fp = cfopen((char *)filename, "rb");
    if (!fp) return 0;

    flen = cfilelength(fp);
    if (flen < 0x61C) {
        cfclose(fp);
        return 0;
    }

    buf = (ubyte *)malloc(flen);
    if (!buf) {
        cfclose(fp);
        return 0;
    }
    if (cfread(buf, 1, flen, fp) != flen) {
        free(buf);
        cfclose(fp);
        return 0;
    }
    cfclose(fp);

    if (memcmp(buf + 2, "ADLIB-", 6) != 0) {
        free(buf);
        return 0;
    }

    count     = (int)(buf[8] | (buf[9] << 8));
    off_names = (unsigned long)buf[12] | ((unsigned long)buf[13] << 8)
              | ((unsigned long)buf[14] << 16) | ((unsigned long)buf[15] << 24);
    off_data  = (unsigned long)buf[16] | ((unsigned long)buf[17] << 8)
              | ((unsigned long)buf[18] << 16) | ((unsigned long)buf[19] << 24);

    if (count > 128) count = 128;

    for (i = 0; i < count; i++) {
        unsigned long n_off = off_names + (unsigned long)i * 12UL;
        unsigned long idx, d_off;
        if (n_off + 12UL > (unsigned long)flen) break;
        idx = (unsigned long)(buf[n_off] | (buf[n_off + 1] << 8));
        if (drum_notes)
            drum_notes[i] = buf[n_off + 2];
        d_off = off_data + idx * 30UL;
        if (d_off + 30UL <= (unsigned long)flen) {
            bnk_convert_timbre(buf + d_off, &dst[i]);
            if (memcmp(buf + n_off + 3, "Blank", 5) == 0 ||
                memcmp(buf + n_off + 3, "nosound", 7) == 0) {
                dst[i].c_ksl = 0x3F;
                dst[i].m_ksl = 0x3F;
            }
        }
    }

    free(buf);
    return 1;
}

void hmp_midi_load_banks(const char *melodic_file, const char *drum_file)
{
    if (melodic_file && melodic_file[0]) {
        if (bnk_load_file(melodic_file, bnk_melodic, NULL))
            bnk_melodic_loaded = 1;
    }
    if (drum_file && drum_file[0]) {
        if (bnk_load_file(drum_file, bnk_drum, bnk_drum_note))
            bnk_drum_loaded = 1;
    }
}

static int mpu_wait_write(void)
{
    int i;
    for (i = 0; i < 4000; i++) {
        if ((inp(mpu_port + 1) & 0x40) == 0)
            return 1;
    }
    return 0;
}

static void mpu_write_data(ubyte b)
{
    if (mpu_wait_write())
        outp(mpu_port, b);
}

static int mpu_init_uart(int port)
{
    int i, ok = 0;
    mpu_port = port;

    /* Reset MPU-401 (0xFF) */
    if (!mpu_wait_write()) return 0;
    outp(mpu_port + 1, 0xFF);
    for (i = 0; i < 4000; i++) {
        if ((inp(mpu_port + 1) & 0x80) == 0) {
            if (inp(mpu_port) == 0xFE) {
                ok = 1;
                break;
            }
        }
    }
    if (!ok) return 0;

    /* Enter UART mode (0x3F) */
    if (!mpu_wait_write()) return 0;
    outp(mpu_port + 1, 0x3F);
    for (i = 0; i < 4000; i++) {
        if ((inp(mpu_port + 1) & 0x80) == 0) {
            inp(mpu_port);
            break;
        }
    }
    /* Send GM System On SysEx (F0 7E 7F 09 01 F7) */
    mpu_write_data(0xF0); mpu_write_data(0x7E); mpu_write_data(0x7F);
    mpu_write_data(0x09); mpu_write_data(0x01); mpu_write_data(0xF7);
    return 1;
}

static void mpu_all_notes_off(void)
{
    int ch;
    for (ch = 0; ch < 16; ch++) {
        mpu_write_data((ubyte)(0xB0 | ch));
        mpu_write_data(123); /* All Notes Off */
        mpu_write_data(0);
        mpu_write_data((ubyte)(0xB0 | ch));
        mpu_write_data(120); /* All Sound Off */
        mpu_write_data(0);
    }
}

static void mpu_send_ch_vol(int ch)
{
    int v = (int)((long)midi_ch_vol[ch & 15] * (long)hmp_volume / 127L);
    if (v < 0) v = 0;
    if (v > 127) v = 127;
    mpu_write_data((ubyte)(0xB0 | (ch & 15)));
    mpu_write_data(7);
    mpu_write_data((ubyte)v);
}

int hmp_midi_init(int port)
{
    int i;
    for (i = 0; i < 16; i++) {
        midi_ch_prog[i] = 0;
        midi_ch_vol[i]  = 100;
        midi_ch_expr[i] = 127;
        midi_ch_pan[i]  = 64;
        midi_ch_bend[i] = 0;
    }

    if (port > 0 && port < 0x380) {
        if (mpu_init_uart(port)) {
            midi_use_mpu = 1;
            opl_ready = 1;
            mpu_all_notes_off();
            return 1;
        }
        /* Fall back to OPL3 if no MPU-401 responds */
        opl_port = OPL_BASE_PORT;
    } else if (port > 0) {
        opl_port = port;
    }

    midi_use_mpu = 0;
    opl_reset();
    opl_ready = 1;
    return 1;
}

void hmp_midi_stop(void)
{
    _disable();
    hmp_playing = 0;
    _enable();

    if (midi_use_mpu) mpu_all_notes_off(); else opl_all_notes_off();

    if (hmp_buf) {
        free(hmp_buf);
        hmp_buf = NULL;
    }
    hmp_num_tracks = 0;
}

void hmp_midi_close(void)
{
    hmp_midi_stop();
    if (opl_ready) {
        if (midi_use_mpu) mpu_all_notes_off(); else opl_reset();
        opl_ready = 0;
    }
}

void hmp_midi_set_volume(int vol_0_to_127)
{
    int v;
    if (vol_0_to_127 < 0) vol_0_to_127 = 0;
    if (vol_0_to_127 > 127) vol_0_to_127 = 127;
    hmp_volume = vol_0_to_127;
    if (opl_ready) {
        if (midi_use_mpu) {
            for (v = 0; v < 16; v++)
                mpu_send_ch_vol(v);
        } else {
            for (v = 0; v < OPL_NUM_VOICES; v++) {
                if (opl_voices[v].active)
                    opl_set_voice_vol(v);
            }
        }
    }
}

static unsigned long hmp_read_vlq(const ubyte **p, const ubyte *end)
{
    unsigned long val = 0;
    int shift = 0;
    ubyte b;
    while (*p < end) {
        b = *(*p)++;
        val |= ((unsigned long)(b & 0x7F)) << shift;
        if (b & 0x80) break;
        shift += 7;
        if (shift > 28) break;
    }
    return val;
}

static unsigned long rd_u32(const ubyte *p)
{
    return (unsigned long)p[0]
         | ((unsigned long)p[1] << 8)
         | ((unsigned long)p[2] << 16)
         | ((unsigned long)p[3] << 24);
}

static void hmp_rewind_tracks(void)
{
    int i;
    hmp_cur_tick = 0;
    hmp_frac_acc = 0;
    for (i = 0; i < 16; i++) {
        midi_ch_vol[i]  = 100;
        midi_ch_expr[i] = 127;
        midi_ch_pan[i]  = 64;
        midi_ch_bend[i] = 0;
    }
    for (i = 0; i < hmp_num_tracks; i++) {
        hmp_tracks[i].ptr = hmp_tracks[i].start;
        hmp_tracks[i].finished = 0;
        if (hmp_tracks[i].ptr < hmp_tracks[i].end)
            hmp_tracks[i].next_tick = hmp_read_vlq(&hmp_tracks[i].ptr, hmp_tracks[i].end);
        else
            hmp_tracks[i].finished = 1;
    }
}

int hmp_midi_play(const char *filename, int loop)
{
    CFILE *fp;
    int flen, i;
    unsigned long ntracks, tps, off, tlen;

    if (!opl_ready || !filename || !filename[0]) return 0;

    hmp_midi_stop();

    fp = cfopen((char *)filename, "rb");
    if (!fp) return 0;

    flen = cfilelength(fp);
    if (flen < 0x320) {
        cfclose(fp);
        return 0;
    }

    hmp_buf = (ubyte *)malloc(flen);
    if (!hmp_buf) {
        cfclose(fp);
        return 0;
    }

    if (cfread(hmp_buf, 1, flen, fp) != flen) {
        free(hmp_buf);
        hmp_buf = NULL;
        cfclose(fp);
        return 0;
    }
    cfclose(fp);

    if (memcmp(hmp_buf, "HMIMIDIP", 8) != 0) {
        free(hmp_buf);
        hmp_buf = NULL;
        return 0;
    }

    ntracks = rd_u32(hmp_buf + 0x30);
    tps     = rd_u32(hmp_buf + 0x38);
    if (tps < 30 || tps > 480) tps = 120;
    hmp_tempo_tps = (int)tps;

    off = (memcmp(hmp_buf + 8, "013195", 6) == 0) ? 0x388UL : 0x308UL;

    if (ntracks > HMP_MAX_TRACKS) ntracks = HMP_MAX_TRACKS;
    hmp_num_tracks = 0;

    for (i = 0; i < (int)ntracks && off + 12 <= (unsigned long)flen; i++) {
        tlen = rd_u32(hmp_buf + off + 4);
        if (tlen < 12 || off + tlen > (unsigned long)flen) break;
        hmp_tracks[hmp_num_tracks].start = hmp_buf + off + 12;
        hmp_tracks[hmp_num_tracks].end   = hmp_buf + off + tlen;
        hmp_num_tracks++;
        off += tlen;
    }

    if (hmp_num_tracks == 0) {
        free(hmp_buf);
        hmp_buf = NULL;
        return 0;
    }

    hmp_loop = loop;
    hmp_rewind_tracks();

    _disable();
    hmp_playing = 1;
    _enable();
    return 1;
}

static void hmp_step_one_tick(void)
{
    int i, any_active = 0, ch, v;
    hmp_track_t *tr;
    ubyte st, d1, d2, mtype, mlen;

    for (i = 0; i < hmp_num_tracks; i++) {
        tr = &hmp_tracks[i];
        if (tr->finished) continue;
        any_active = 1;

        while (!tr->finished && tr->next_tick <= hmp_cur_tick) {
            if (tr->ptr >= tr->end) {
                tr->finished = 1;
                break;
            }
            st = *tr->ptr++;
            if (st == 0xFF) {
                if (tr->ptr + 2 > tr->end) { tr->finished = 1; break; }
                mtype = *tr->ptr++;
                mlen  = *tr->ptr++;
                if (mtype == 0x2F) {
                    tr->finished = 1;
                    break;
                }
                tr->ptr += mlen;
            } else if ((st & 0xF0) == 0xC0) {
                if (tr->ptr >= tr->end) { tr->finished = 1; break; }
                d1 = *tr->ptr++;
                midi_ch_prog[st & 0x0F] = d1;
                if (midi_use_mpu) {
                    if ((st & 0x0F) != 9) {
                        mpu_write_data(st);
                        mpu_write_data(d1);
                    }
                }
            } else if ((st & 0xF0) == 0xD0) {
                if (tr->ptr >= tr->end) { tr->finished = 1; break; }
                d1 = *tr->ptr++;
                if (midi_use_mpu) {
                    mpu_write_data(st);
                    mpu_write_data(d1);
                }
            } else if (st >= 0x80 && st < 0xF0) {
                if (tr->ptr + 2 > tr->end) { tr->finished = 1; break; }
                d1 = *tr->ptr++;
                d2 = *tr->ptr++;
                ch = st & 0x0F;
                if (midi_use_mpu) {
                    if (ch == 9 && (((st & 0xF0) == 0x80) || (((st & 0xF0) == 0x90) && d2 == 0))) {
                        /* Let drum samples ring out naturally */
                    } else if ((st & 0xF0) == 0xB0 && d1 == 7) {
                        midi_ch_vol[ch] = d2;
                        mpu_send_ch_vol(ch);
                    } else {
                        mpu_write_data(st);
                        mpu_write_data(d1);
                        mpu_write_data(d2);
                    }
                } else
                if ((st & 0xF0) == 0x90) {
                    opl_note_on(ch, d1, d2);
                } else if ((st & 0xF0) == 0x80) {
                    opl_note_off(ch, d1);
                } else if ((st & 0xF0) == 0xB0) {
                    if (d1 == 7) {
                        midi_ch_vol[ch] = d2;
                        for (v = 0; v < OPL_NUM_VOICES; v++) {
                            if (opl_voices[v].active && opl_voices[v].midi_ch == ch)
                                opl_set_voice_vol(v);
                        }
                    } else if (d1 == 11) {
                        midi_ch_expr[ch] = d2;
                        for (v = 0; v < OPL_NUM_VOICES; v++) {
                            if (opl_voices[v].active && opl_voices[v].midi_ch == ch)
                                opl_set_voice_vol(v);
                        }
                    } else if (d1 == 10) {
                        midi_ch_pan[ch] = d2;
                        for (v = 0; v < OPL_NUM_VOICES; v++) {
                            if (opl_voices[v].active && opl_voices[v].midi_ch == ch)
                                opl_write(v / 9, (ubyte)(0xC0 + (v % 9)), (ubyte)(opl_voices[v].fb_conn | opl_pan_bits(ch)));
                        }
                    } else if (d1 == 123 || d1 == 120) {
                        for (v = 0; v < OPL_NUM_VOICES; v++) {
                            if (opl_voices[v].active && opl_voices[v].midi_ch == ch) {
                                opl_write(v / 9, (ubyte)(0xB0 + (v % 9)), 0x00);
                                opl_voices[v].active = 0;
                            }
                        }
                    }
                } else if ((st & 0xF0) == 0xE0) {
                    midi_ch_bend[ch] = ((int)d1 | ((int)d2 << 7)) - 8192;
                    for (v = 0; v < OPL_NUM_VOICES; v++) {
                        if (opl_voices[v].active && opl_voices[v].midi_ch == ch)
                            opl_update_voice_pitch(v);
                    }
                }
            }

            if (!tr->finished && tr->ptr < tr->end)
                tr->next_tick += hmp_read_vlq(&tr->ptr, tr->end);
            else
                tr->finished = 1;
        }
    }

    hmp_cur_tick++;

    if (!any_active) {
        if (hmp_loop) {
            if (midi_use_mpu) mpu_all_notes_off(); else opl_all_notes_off();
            hmp_rewind_tracks();
        } else {
            hmp_playing = 0;
        }
    }
}

void hmp_midi_irq_tick(void)
{
    if (!hmp_playing || hmp_busy) return;
    hmp_busy = 1;

    hmp_frac_acc += (unsigned long)hmp_tempo_tps * 128UL;
    while (hmp_frac_acc >= 11025UL) {
        hmp_frac_acc -= 11025UL;
        if (!hmp_playing) break;
        hmp_step_one_tick();
    }

    hmp_busy = 0;
}
