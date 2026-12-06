// Band-limited resampler to 48 kHz for the radio player (play() in vi_radio.c). Include after stdlib.h, string.h and
// math.h.
/* It replaces linear interpolation, which lost 1.2 / 2.2 / 3.8 dB at 9 / 12.4 / 17.5 kHz on 44.1 kHz files (console,
   2026-12-04) and let the images of the treble fold back into the band (a 10 kHz tone left one at 13.9 kHz, -22 dB).
   Windowed sinc: Kaiser window (beta 9, about 90 dB down), RS_ZC zero crossings per side at the lower of the two rates,
   cutoff at half the lower rate. For a 44.1 kHz file: flat to 20 kHz, and every image or alias that would land below
   20 kHz is at least 90 dB down. Polyphase table of RS_PH phases with linear interpolation between neighbouring phases.
   The read position is an exact fraction (rate / 48000 in lowest terms), so it never drifts, and 44.1 / 22.05 / 11.025 /
   88.2 kHz files (denominators 160 / 320 / 640 / 80) always land on a table phase. 48 kHz files pass through unchanged.
   Cost per output frame: 2 x taps multiply-adds (64 taps up to 48 kHz, more when a file has a higher rate). */
#define RS_OUT 48000
#define RS_ZC  32                               /* zero crossings per side */
#define RS_PH  640                              /* table phases: a multiple of 160, 320 and 640 */
typedef struct {
    unsigned num, den, acc, taps, pass, primed; /* read position i + acc / den input frames; step num / den */
    size_t i, n, cap;                           /* frames in buf: n, room: cap */
    float *coef, *buf, last[2];                 /* (RS_PH + 1) x taps coefficients; stereo frames */
} rs_t;
static double rs_i0(double x) {                 /* modified Bessel I0, for the Kaiser window */
    double s = 1, t = 1;
    for (int k = 1; k < 60 && t > 1e-14 * s; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; }
    return s;
}
static void rs_close(rs_t *r) { free(r->coef); free(r->buf); memset(r, 0, sizeof *r); }
/* 0 = ready for input of `rate` Hz in pushes of at most `chunk` frames */
static int rs_open(rs_t *r, unsigned rate, unsigned chunk) {
    memset(r, 0, sizeof *r);
    if (rate < 4000 || rate > 768000) return -1;
    unsigned a = rate, b = RS_OUT;
    while (b) { unsigned t = a % b; a = b; b = t; }
    r->num = rate / a; r->den = RS_OUT / a; r->pass = rate == RS_OUT;
    double s = rate > RS_OUT ? (double)rate / RS_OUT : 1;   /* downsampling: cutoff 24 kHz, the kernel s times wider */
    unsigned half = r->pass ? 1 : (unsigned)ceil(RS_ZC * s);
    r->taps = 2 * half; r->cap = chunk + r->taps + half;
    if (!(r->buf = malloc(sizeof(float) * 2 * r->cap))) return -1;
    if (r->pass) return 0;
    if (!(r->coef = malloc(sizeof(float) * (RS_PH + 1) * r->taps))) { rs_close(r); return -1; }
    const double beta = 9, w0 = rs_i0(beta);
    for (unsigned p = 0; p <= RS_PH; p++) {
        float *c = r->coef + (size_t)p * r->taps; double sum = 0;
        for (unsigned k = 0; k < r->taps; k++) {
            double d = ((double)k - (half - 1) - (double)p / RS_PH) / s, u = d / RS_ZC, h = 0;   /* d: lower-rate periods */
            if (u > -1 && u < 1) h = (d == 0 ? 1 : sin(M_PI * d) / (M_PI * d)) * rs_i0(beta * sqrt(1 - u * u)) / w0;
            c[k] = (float)h; sum += h;
        }
        for (unsigned k = 0; k < r->taps; k++) c[k] = (float)(c[k] / sum);     /* unity gain at DC for every phase */
    }
    return 0;
}
static void rs_put(rs_t *r, float l, float rr) { r->buf[2 * r->n] = l; r->buf[2 * r->n + 1] = rr; r->n++; }
/* appends `frames` int16 frames of `ch` channels (mono goes to both sides) */
static void rs_push(rs_t *r, const int16_t *in, long frames, unsigned ch) {
    if (frames <= 0) return;
    memmove(r->buf, r->buf + 2 * r->i, sizeof(float) * 2 * (r->n - r->i));
    r->n -= r->i; r->i = 0;
    if (!r->primed) {                           /* before the first frame: copies of it (no step at a song's start) */
        r->primed = 1;
        float l = in[0], rr = ch > 1 ? in[1] : l;
        for (unsigned k = 1; !r->pass && k < r->taps / 2; k++) rs_put(r, l, rr);
    }
    for (long f = 0; f < frames && r->n < r->cap; f++) rs_put(r, in[f * ch], ch > 1 ? in[f * ch + 1] : in[f * ch]);
    r->last[0] = r->buf[2 * r->n - 2]; r->last[1] = r->buf[2 * r->n - 1];
}
/* end of the song: copies of the last frame, so the output reaches it */
static void rs_flush(rs_t *r) {
    if (!r->primed || r->pass) return;
    memmove(r->buf, r->buf + 2 * r->i, sizeof(float) * 2 * (r->n - r->i));
    r->n -= r->i; r->i = 0;
    for (unsigned k = 0; k < r->taps / 2 && r->n < r->cap; k++) rs_put(r, r->last[0], r->last[1]);
}
/* up to `max` 48 kHz stereo frames into out; returns how many (0 = needs more input) */
static int rs_pull(rs_t *r, float *out, int max) {
    int k = 0;
    if (r->pass) {
        k = r->n - r->i < (size_t)max ? (int)(r->n - r->i) : max;
        memcpy(out, r->buf + 2 * r->i, sizeof(float) * 2 * k);
        r->i += k;
        return k;
    }
    for (; k < max && r->i + r->taps <= r->n; k++) {
        unsigned long ph = (unsigned long)r->acc * RS_PH, p = ph / r->den;
        float a = (float)(ph % r->den) / (float)r->den, l = 0, rr = 0;
        const float *c0 = r->coef + p * r->taps, *c1 = c0 + r->taps, *x = r->buf + 2 * r->i;
        if (a == 0) for (unsigned j = 0; j < r->taps; j++) { l += x[2 * j] * c0[j]; rr += x[2 * j + 1] * c0[j]; }
        else for (unsigned j = 0; j < r->taps; j++) { float c = c0[j] + a * (c1[j] - c0[j]); l += x[2 * j] * c; rr += x[2 * j + 1] * c; }
        out[2 * k] = l; out[2 * k + 1] = rr;
        r->acc += r->num; r->i += r->acc / r->den; r->acc %= r->den;
    }
    return k;
}
