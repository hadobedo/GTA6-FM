// VI-Patch radio decoders. Third-party single-file decoders, licence headers kept in their files:
//   dr_mp3 / dr_flac / dr_wav (mackron/dr_libs) - public domain or MIT-0
//   stb_vorbis (nothings/stb)                    - public domain or MIT
#define DR_MP3_IMPLEMENTATION
#include "../third_party/dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "../third_party/dr_flac.h"
#define DR_WAV_IMPLEMENTATION
#include "../third_party/dr_wav.h"
#include "../third_party/stb_vorbis.c"
#include <stdlib.h>
#include <strings.h>
#include "decoders.h"

struct vr_dec {
    int kind;                                  // 1 mp3, 2 flac, 3 wav, 4 ogg
    unsigned ch;
    drmp3 mp3;
    drflac *flac;
    drwav wav;
    stb_vorbis *ogg;
};

static int ext_is(const char *p, const char *e) {
    size_t n = strlen(p), m = strlen(e);
    return n > m && !strcasecmp(p + n - m, e);
}

int vr_is_audio(const char *p) {
    return ext_is(p, ".mp3") || ext_is(p, ".flac") || ext_is(p, ".wav") || ext_is(p, ".ogg");
}

vr_dec *vr_open(const char *path, unsigned *rate, unsigned *ch) {
    vr_dec *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    if (ext_is(path, ".mp3") && drmp3_init_file(&d->mp3, path, NULL)) {
        d->kind = 1; *rate = d->mp3.sampleRate; *ch = d->mp3.channels;
    } else if (ext_is(path, ".flac") && (d->flac = drflac_open_file(path, NULL))) {
        d->kind = 2; *rate = d->flac->sampleRate; *ch = d->flac->channels;
    } else if (ext_is(path, ".wav") && drwav_init_file(&d->wav, path, NULL)) {
        d->kind = 3; *rate = d->wav.sampleRate; *ch = d->wav.channels;
    } else if (ext_is(path, ".ogg")) {
        int err = 0;
        d->ogg = stb_vorbis_open_filename(path, &err, NULL);
        if (d->ogg) { stb_vorbis_info i = stb_vorbis_get_info(d->ogg); d->kind = 4; *rate = i.sample_rate; *ch = (unsigned)i.channels; }
    }
    if (!d->kind || !*ch || !*rate) { free(d); return NULL; }
    d->ch = *ch;
    return d;
}

long vr_read(vr_dec *d, int16_t *buf, long frames) {
    switch (d->kind) {
    case 1: return (long)drmp3_read_pcm_frames_s16(&d->mp3, (drmp3_uint64)frames, buf);
    case 2: return (long)drflac_read_pcm_frames_s16(d->flac, (drflac_uint64)frames, buf);
    case 3: return (long)drwav_read_pcm_frames_s16(&d->wav, (drwav_uint64)frames, buf);
    case 4: return (long)stb_vorbis_get_samples_short_interleaved(d->ogg, (int)d->ch, buf, (int)(frames * d->ch));
    }
    return 0;
}

void vr_close(vr_dec *d) {
    if (!d) return;
    switch (d->kind) {
    case 1: drmp3_uninit(&d->mp3); break;
    case 2: drflac_close(d->flac); break;
    case 3: drwav_uninit(&d->wav); break;
    case 4: stb_vorbis_close(d->ogg); break;
    }
    free(d);
}

unsigned long long vr_length(vr_dec *d) {
    switch (d->kind) {
    case 1: return (unsigned long long)drmp3_get_pcm_frame_count(&d->mp3);
    case 2: return (unsigned long long)d->flac->totalPCMFrameCount;
    case 3: return (unsigned long long)d->wav.totalPCMFrameCount;
    case 4: return (unsigned long long)stb_vorbis_stream_length_in_samples(d->ogg);
    }
    return 0;
}

int vr_seek(vr_dec *d, unsigned long long frame) {
    switch (d->kind) {
    case 1: return drmp3_seek_to_pcm_frame(&d->mp3, frame) ? 0 : -1;
    case 2: return drflac_seek_to_pcm_frame(d->flac, frame) ? 0 : -1;
    case 3: return drwav_seek_to_pcm_frame(&d->wav, frame) ? 0 : -1;
    case 4: return stb_vorbis_seek(d->ogg, (unsigned)frame) ? 0 : -1;
    }
    return -1;
}
