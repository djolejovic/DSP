#include "fx.h"
#include "io.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BLOCK_SIZE   IO_BLOCK_SIZE
#define sampleBuffer IO_sampleBuffer

/* ============================================================================
 * Interna implementacija FX modula prema šemi iz zadatka:
 *
 *  - Ulazi:  CH0, CH1 (stereo)
 *  - Gejnovi: CH0 = -8.5 dB, CH1 = -5.5 dB
 *  - Gornja grana: CH0 -> BPF(f0 = (10+n) kHz, Q≈2) -> -1.5 dB
 *  - Donja grana: (CH0 + CH1) -> -2 dB -> opcioni Delay D = (n+1)*22 ms (kontrola SCHn)
 *  - Izlaz: CHn = upper + lower, za n = 0..5
 * ============================================================================
 */

static FX_ControlPanel moduleControl;

/* ----------------------------
 * Pomoćne funkcije za gejn
 * ---------------------------- */

static inline double db_to_linear(double db)
{
    return pow(10.0, db / 20.0);
}

static const double gain_ch0_db       = -8.5;
static const double gain_ch1_db       = -5.5;
static const double gain_upper_db     = -1.5;
static const double gain_lower_db     = -2.0;

static double gain_ch0;
static double gain_ch1;
static double gain_upper;
static double gain_lower;

/* ----------------------------
 * Biquad BPF implementacija
 * ---------------------------- */

typedef struct
{
    double b0, b1, b2;
    double a1, a2;
    double z1, z2;
} BiquadState;

static BiquadState bpfStates[FX_MAX_OUTPUT_CHANNELS];

static void biquad_init(BiquadState* s)
{
    s->b0 = 0.0; s->b1 = 0.0; s->b2 = 0.0;
    s->a1 = 0.0; s->a2 = 0.0;
    s->z1 = 0.0; s->z2 = 0.0;
}

/* Dizajn band-pass biquada: f0 – centralna frekvencija, Q – faktor kvaliteta */
static void design_bandpass(BiquadState* s, double fs, double f0, double Q)
{
    double omega = 2.0 * M_PI * f0 / fs;
    double sin_omega = sin(omega);
    double cos_omega = cos(omega);
    double alpha = sin_omega / (2.0 * Q);

    double b0 =  alpha;
    double b1 =  0.0;
    double b2 = -alpha;
    double a0 =  1.0 + alpha;
    double a1 = -2.0 * cos_omega;
    double a2 =  1.0 - alpha;

    /* normalizacija */
    s->b0 = b0 / a0;
    s->b1 = b1 / a0;
    s->b2 = b2 / a0;
    s->a1 = a1 / a0;
    s->a2 = a2 / a0;
    s->z1 = 0.0;
    s->z2 = 0.0;
}

static inline double biquad_process(BiquadState* s, double x)
{
    /* Direct Form I (transposed) */
    double y = s->b0 * x + s->z1;
    s->z1 = s->b1 * x - s->a1 * y + s->z2;
    s->z2 = s->b2 * x - s->a2 * y;
    return y;
}

/* ----------------------------
 * Delay linija
 * ---------------------------- */

typedef struct
{
    double* delayBuffer;
    double* bufferEndPointer;
    double* readPointer;
    double* writePointer;
    int     delaySamples;
    int     bufferSize;
} DelayState;

/* Maksimalno kašnjenje: (6 * 22 ms) @ 48 kHz ≈ 6336 uzoraka.
 * Za rezervu koristimo 8192. */
#define MAX_DELAY_SAMPLES 8192

static DelayState delayStates[FX_MAX_OUTPUT_CHANNELS];
static double delayBuffers[FX_MAX_OUTPUT_CHANNELS][MAX_DELAY_SAMPLES];

static void delay_init(DelayState* state, double* buffer, int bufferSize, int delaySamples)
{
    if (delaySamples > bufferSize)
        delaySamples = bufferSize;

    state->delayBuffer      = buffer;
    state->bufferEndPointer = buffer + (bufferSize - 1);
    state->bufferSize       = bufferSize;
    state->delaySamples     = delaySamples;
    state->writePointer     = buffer;
    state->readPointer      = buffer + (bufferSize - delaySamples);

    memset(buffer, 0, sizeof(double) * bufferSize);
}

static inline double delay_process(DelayState* state, double x)
{
    double y = *state->readPointer;

    *state->writePointer = x;

    state->writePointer++;
    if (state->writePointer > state->bufferEndPointer)
        state->writePointer = state->delayBuffer;

    state->readPointer++;
    if (state->readPointer > state->bufferEndPointer)
        state->readPointer = state->delayBuffer;

    return y;
}

/* ----------------------------
 * Sabiranje sa ograničenjem
 * ---------------------------- */

static inline double add_limited(double a, double b)
{
    double y = a + b;
    if (y > 1.0)  y = 1.0;
    if (y < -1.0) y = -1.0;
    return y;
}

/* ----------------------------
 * Inicijalizacija FX modula
 * ---------------------------- */

void FX_init(FX_ControlPanel* controlsInit)
{
    /* Sačuvaj korisničke kontrole */
    memcpy(&moduleControl, controlsInit, sizeof(FX_ControlPanel));

    /* Prebaci dB u linearni gejn – samo jednom */
    gain_ch0   = db_to_linear(gain_ch0_db);
    gain_ch1   = db_to_linear(gain_ch1_db);
    gain_upper = db_to_linear(gain_upper_db);
    gain_lower = db_to_linear(gain_lower_db);

    /* Pretpostavljena frekvencija uzorkovanja – 48 kHz
     * (u projektu se koriste 48 kHz WAV fajlovi). */
    const double fs = 48000.0;
    const double Q  = 2.0; /* približan Q iz šeme */

    /* Inicijalizacija BPF i delay-a za svaki izlazni kanal CHn */
    for (int n = 0; n < FX_MAX_OUTPUT_CHANNELS; ++n)
    {
        /* BPF centralna frekvencija: (10 + n) kHz */
        double f0 = (10.0 + (double)n) * 1000.0;
        biquad_init(&bpfStates[n]);
        design_bandpass(&bpfStates[n], fs, f0, Q);

        /* Delay (n+1)*22 ms */
        int delaySamples = (int)((double)(n + 1) * 22.0 * fs / 1000.0);
        if (delaySamples < 1) delaySamples = 1;
        delay_init(&delayStates[n], delayBuffers[n], MAX_DELAY_SAMPLES, delaySamples);
    }
}

/* ----------------------------
 * Obrada jednog bloka
 * ---------------------------- */

void FX_processBlock(void)
{
    if (!moduleControl.on)
        return;

    for (int32_t i = 0; i < BLOCK_SIZE; ++i)
    {
        double ch0_in = sampleBuffer[0][i];
        double ch1_in = sampleBuffer[1][i];

        if (moduleControl.mute)
        {
            ch0_in = 0.0;
            ch1_in = 0.0;
        }

        /* Ulazni gejnovi */
        double ch0_g = ch0_in * gain_ch0;
        double ch1_g = ch1_in * gain_ch1;

        /* Gornja grana: CH0 -> BPF -> -1.5 dB */
        for (int n = 0; n < FX_MAX_OUTPUT_CHANNELS; ++n)
        {
            /* Ako kanal nije aktivan po maski – postavi na 0 i preskoči */
            if (!(moduleControl.outputChannelMask & (1u << n)))
            {
                sampleBuffer[n][i] = 0.0;
                continue;
            }

            double upper = biquad_process(&bpfStates[n], ch0_g);
            upper *= gain_upper;

            /* Donja grana: (CH0 + CH1) -> -2 dB -> opcioni delay */
            double lower = add_limited(ch0_g, ch1_g);
            lower *= gain_lower;

            double delayed = delay_process(&delayStates[n], lower);
            if (moduleControl.schn[n])
            {
                lower = delayed;
            }

            /* Saberi grane i upiši u CHn */
            sampleBuffer[n][i] = add_limited(upper, lower);
        }
    }
}