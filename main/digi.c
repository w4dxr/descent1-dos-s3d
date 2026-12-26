#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "fix.h"
#include "vecmat.h"
#include "types.h"
#include "args.h"
#include "digi.h"
#include "sounds.h"
#include "gr.h"
#include "piggy.h"
#include "object.h"
#include "player.h"
#include "gameseg.h"

/* From main/sb_digi.c */
extern int  sb_digi_init(void);
extern void sb_digi_close(void);
extern void sb_digi_set_master_vol(int vol_0_to_32767);
extern void sb_digi_stop_all(void);
extern int  sb_digi_is_playing(int soundno);
extern void sb_digi_play(const ubyte *data, int len, int vol_0_to_32767, int pan_0_to_65535, int soundno, int no_dups);


/* From main/hmp_midi.c */
extern int  hmp_midi_init(int port);
extern void hmp_midi_close(void);
extern int  hmp_midi_play(const char *filename, int loop);
extern void hmp_midi_stop(void);
extern void hmp_midi_set_volume(int vol_0_to_127);
extern void hmp_midi_load_banks(const char *melodic_file, const char *drum_file);

int digi_driver_board        = 0;
int digi_driver_port         = 0;
int digi_driver_irq          = 0;
int digi_driver_dma          = 0;
int digi_midi_type           = 0;
int digi_midi_port           = 0;
int digi_timer_rate          = 9943;
int digi_lomem               = 0;
int digi_sounds_initialized  = 0;
int digi_total_locks         = 0;

static int Digi_initialized  = 0;
static int digi_volume       = 32767;
static int midi_volume       = 127;
static int digi_max_channels = 8;

int digi_xlat_sound(int soundno)
{
    if (soundno < 0 || soundno >= MAX_SOUNDS)
        return -1;
    if (Sounds[soundno] == 255)
        return -1;
    return (int)Sounds[soundno];
}

void digi_close_midi(void) { hmp_midi_close(); }

void digi_close_digi(void)
{
    if (Digi_initialized) {
        sb_digi_close();
        Digi_initialized = 0;
    }
}

void digi_close(void)
{
    digi_close_midi();
    digi_close_digi();
}

int digi_load_fm_banks(char *melodic_file, char *drum_file)
{
    (void)melodic_file;
    (void)drum_file;
    return 0;
}

int digi_init_midi(void)
{
    if (FindArg("-nomusic"))
        return 0;
    if (hmp_midi_init(FindArg("-gm") ? 0x330 : 0x388)) {
        digi_midi_type = 1;
        digi_midi_port = 0x388;
        hmp_midi_set_volume(midi_volume);
    }
    return 0;
}

int digi_init_digi(void)
{
    if (FindArg("-nosound"))
        return 0;

    if (sb_digi_init()) {
        Digi_initialized = 1;
        digi_driver_board = 1;
        sb_digi_set_master_vol(digi_volume);
        atexit((void (*)(void))digi_close);
        return 0;
    }
    return 1;
}

int digi_init(void)
{
    digi_init_digi();
    digi_init_midi();
    return 0;
}

void digi_reset(void)
{
    sb_digi_stop_all();
}

void digi_unlock_sound_data(int soundnum)
{
    (void)soundnum;
}

void digi_reset_digi_sounds(void)
{
    sb_digi_stop_all();
}

void digi_set_max_channels(int n)
{
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    digi_max_channels = n;
}

int digi_get_max_channels(void)
{
    return digi_max_channels;
}

int digi_is_sound_playing(int soundno)
{
    int s = digi_xlat_sound(soundno);
    if (!Digi_initialized || s < 0) return 0;
    return sb_digi_is_playing(s);
}

static void digi_play_internal(int soundno, int vol_32k, int pan_64k, int no_dups)
{
    int s;
    digi_sound *snd;

    if (!Digi_initialized) return;
    s = digi_xlat_sound(soundno);
    if (s < 0 || s >= MAX_SOUND_FILES) return;

    snd = &GameSounds[s];
    if (!snd->data || snd->length <= 0) return;

    sb_digi_play(snd->data, snd->length, vol_32k, pan_64k, s, no_dups);
}

void digi_play_sample_once(int soundno, fix max_volume)
{
    int vol = fixmul(max_volume, 32767);
    digi_play_internal(soundno, vol, 32768, 1);
}

void digi_play_sample(int soundno, fix max_volume)
{
    int vol = fixmul(max_volume, 32767);
    digi_play_internal(soundno, vol, 32768, 0);
}

void digi_play_sample_3d(int soundno, int angle, int volume, int no_dups)
{
    digi_play_internal(soundno, volume, angle, no_dups);
}

void digi_set_midi_volume(int mvolume)
{
    if (mvolume <= 0) {
        midi_volume = 0;
    } else if (mvolume <= 8) {
        midi_volume = (mvolume * 127) / 8;
    } else {
        if (mvolume > 127) mvolume = 127;
        midi_volume = mvolume;
    }
    hmp_midi_set_volume(midi_volume);
}

void digi_set_digi_volume(int dvolume)
{
    if (dvolume <= 0) {
        digi_volume = 0;
    } else if (dvolume <= 8) {
        digi_volume = (dvolume * 32767) / 8;
    } else if (dvolume <= 127) {
        digi_volume = (dvolume * 32767) / 127;
    } else {
        if (dvolume > 32767) dvolume = 32767;
        digi_volume = dvolume;
    }
    sb_digi_set_master_vol(digi_volume);
}

void digi_set_volume(int dvolume, int mvolume)
{
    digi_set_digi_volume(dvolume);
    digi_set_midi_volume(mvolume);
}

void digi_stop_current_song(void) { hmp_midi_stop(); }

void digi_play_midi_song(char *filename, char *melodic_bank, char *drum_bank, int loop)
{
    if (!filename || !filename[0]) {
        hmp_midi_stop();
        return;
    }
    hmp_midi_load_banks("melodic.bnk", "drum.bnk");
    hmp_midi_play(filename, loop);
}

void digi_get_sound_loc(vms_matrix *listener, vms_vector *listener_pos, int listener_seg,
                        vms_vector *sound_pos, int sound_seg, fix max_volume,
                        int *volume, int *pan, fix max_distance)
{
    vms_vector vec_to_sound;
    fix dist, dot;

    (void)listener_seg;
    (void)sound_seg;

    if (max_distance <= 0) max_distance = F1_0 * 256;

    vm_vec_sub(&vec_to_sound, sound_pos, listener_pos);
    dist = vm_vec_normalize_quick(&vec_to_sound);

    if (dist >= max_distance) {
        *volume = 0;
        *pan = 32768;
        return;
    }

    *volume = fixmul(max_volume, fixdiv(max_distance - dist, max_distance)) >> 1;
    if (*volume < 0) *volume = 0;
    if (*volume > 32767) *volume = 32767;

    dot = vm_vec_dot(&listener->rvec, &vec_to_sound);
    *pan = 32768 + (dot >> 1);
    if (*pan < 0) *pan = 0;
    if (*pan > 65535) *pan = 65535;
}

void digi_init_sounds(void)
{
    digi_sounds_initialized = 1;
    sb_digi_stop_all();
}

void digi_start_sound_object(int i)
{
    (void)i;
}

int digi_link_sound_to_object2(int org_soundnum, short objnum, int forever, fix max_volume, fix max_distance)
{
    int vol, pan;
    (void)forever;
    if (!Digi_initialized || objnum < 0 || objnum >= MAX_OBJECTS) return -1;
    digi_get_sound_loc(&Viewer->orient, &Viewer->pos, Viewer->segnum,
                       &Objects[objnum].pos, Objects[objnum].segnum,
                       max_volume, &vol, &pan, max_distance);
    if (vol > 0)
        digi_play_sample_3d(org_soundnum, pan, vol, 0);
    return -1;
}

int digi_link_sound_to_object(int soundnum, short objnum, int forever, fix max_volume)
{
    return digi_link_sound_to_object2(soundnum, objnum, forever, max_volume, F1_0 * 256);
}

int digi_link_sound_to_pos2(int org_soundnum, short segnum, short sidenum, vms_vector *pos, int forever, fix max_volume, fix max_distance)
{
    int vol, pan;
    (void)sidenum;
    (void)forever;
    if (!Digi_initialized || !pos) return -1;
    digi_get_sound_loc(&Viewer->orient, &Viewer->pos, Viewer->segnum,
                       pos, segnum, max_volume, &vol, &pan, max_distance);
    if (vol > 0)
        digi_play_sample_3d(org_soundnum, pan, vol, 0);
    return -1;
}

int digi_link_sound_to_pos(int soundnum, short segnum, short sidenum, vms_vector *pos, int forever, fix max_volume)
{
    return digi_link_sound_to_pos2(soundnum, segnum, sidenum, pos, forever, max_volume, F1_0 * 256);
}

void digi_kill_sound_linked_to_segment(int segnum, int sidenum, int soundnum)
{
    (void)segnum; (void)sidenum; (void)soundnum;
}

void digi_kill_sound_linked_to_object(int objnum)
{
    (void)objnum;
}

void digi_sync_sounds(void) {}

void digi_pause_all(void)
{
    sb_digi_stop_all();
}

void digi_resume_all(void) {}

void digi_stop_all(void)
{
    sb_digi_stop_all();
}
