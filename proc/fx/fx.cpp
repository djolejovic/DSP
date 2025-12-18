#include "fx.h"
#include "haos_api.h"
#include "haos.h"
#include <cmath>
#include <cstring>

#define BLOCK_SIZE BRICK_SIZE
#define sampleBuffer HAOS::getIOChannelPointerTable()

static FX_ControlPanel moduleControl;

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ----------------------------
 * dB -> linear
 * ---------------------------- */
static inline double db_to_linear(double db) {
  return std::pow(10.0, db / 20.0);
}

static constexpr double gain_ch0_db   = -8.5;
static constexpr double gain_ch1_db   = -5.5;
static constexpr double gain_upper_db = -1.5;
static constexpr double gain_lower_db = -2.0;

static double gain_ch0;
static double gain_ch1;
static double gain_upper;
static double gain_lower;

/* ----------------------------
 * Limit helper
 * ---------------------------- */
static inline double clamp1(double x) {
  if (x >  1.0) return  1.0;
  if (x < -1.0) return -1.0;
  return x;
}

static inline double add_limited(double a, double b) {
  return clamp1(a + b);
}

/* ----------------------------
 * Biquad BPF (RBJ bandpass, constant skirt gain)
 * ---------------------------- */
typedef struct {
  double b0, b1, b2;
  double a1, a2;
  double z1, z2;
} BiquadState;

static BiquadState bpfStates[FX_MAX_OUTPUT_CHANNELS];

static void biquad_reset(BiquadState* s) {
  s->b0 = s->b1 = s->b2 = 0.0;
  s->a1 = s->a2 = 0.0;
  s->z1 = s->z2 = 0.0;
}

static inline double biquad_process(BiquadState* s, double x) {
  // Direct Form II Transposed
  double y = s->b0 * x + s->z1;
  s->z1 = s->b1 * x - s->a1 * y + s->z2;
  s->z2 = s->b2 * x - s->a2 * y;
  return y;
}

static void design_bandpass(BiquadState* s, double fs, double f0, double Q) {
  // Clamp f0 to valid range (avoid Nyquist issues)
  const double nyq = 0.5 * fs;
  if (f0 < 10.0) f0 = 10.0;
  if (f0 > 0.49 * fs) f0 = 0.49 * fs;

  const double omega = 2.0 * M_PI * (f0 / fs);
  const double sn = std::sin(omega);
  const double cs = std::cos(omega);
  const double alpha = sn / (2.0 * Q);

  // RBJ bandpass (constant skirt gain, peak gain = Q)
  const double b0 = alpha;
  const double b1 = 0.0;
  const double b2 = -alpha;
  const double a0 = 1.0 + alpha;
  const double a1 = -2.0 * cs;
  const double a2 = 1.0 - alpha;

  s->b0 = b0 / a0;
  s->b1 = b1 / a0;
  s->b2 = b2 / a0;
  s->a1 = a1 / a0;
  s->a2 = a2 / a0;

  s->z1 = 0.0;
  s->z2 = 0.0;
}

/* ----------------------------
 * Delay line
 * ---------------------------- */
typedef struct {
  double* buf;
  int size;
  int delaySamples;
  int w; // write index
} DelayState;

static constexpr int MAX_DELAY_SAMPLES = 8192; // dovoljno za (6*22ms) @ 48k
static DelayState delayStates[FX_MAX_OUTPUT_CHANNELS];
static double delayBuffers[FX_MAX_OUTPUT_CHANNELS][MAX_DELAY_SAMPLES];

static void delay_reset(DelayState* st, double* buffer, int bufferSize, int delaySamples) {
  if (delaySamples < 1) delaySamples = 1;
  if (delaySamples > bufferSize) delaySamples = bufferSize;

  st->buf = buffer;
  st->size = bufferSize;
  st->delaySamples = delaySamples;
  st->w = 0;

  std::memset(buffer, 0, sizeof(double) * bufferSize);
}

static inline double delay_process(DelayState* st, double x) {
  // read position is write - delay (circular)
  int r = st->w - st->delaySamples;
  if (r < 0) r += st->size;

  double y = st->buf[r];
  st->buf[st->w] = x;

  st->w++;
  if (st->w >= st->size) st->w = 0;

  return y;
}

/* ----------------------------
 * Init
 * ---------------------------- */
void FX_init(FX_ControlPanel* controlsInit) {
  std::memcpy(&moduleControl, controlsInit, sizeof(FX_ControlPanel));

  // Ako maska nije setovana, uključi sve izlaze CH0..CH5
  if (moduleControl.outputChannelMask == 0) {
    moduleControl.outputChannelMask = (1u << FX_MAX_OUTPUT_CHANNELS) - 1u;
  }

  // dB -> linear
  gain_ch0   = db_to_linear(gain_ch0_db);
  gain_ch1   = db_to_linear(gain_ch1_db);
  gain_upper = db_to_linear(gain_upper_db);
  gain_lower = db_to_linear(gain_lower_db);

  const double fs = static_cast<double>(HAOS::getInputStreamFS());
  const double Q  = 2.0;

  for (int n = 0; n < FX_MAX_OUTPUT_CHANNELS; ++n) {
    biquad_reset(&bpfStates[n]);

    const double f0 = (10.0 + static_cast<double>(n)) * 1000.0;
    design_bandpass(&bpfStates[n], fs, f0, Q);

    const int delaySamples = static_cast<int>(((n + 1) * 22.0 * fs) / 1000.0);
    delay_reset(&delayStates[n], delayBuffers[n], MAX_DELAY_SAMPLES, delaySamples);
  }
}

/* ----------------------------
 * Process block
 * ---------------------------- */
void FX_processBlock() {
  auto ioTable = sampleBuffer;

  // FX OFF -> jasno postavi izlaze na 0 (bez "starih" uzoraka)
  if (!moduleControl.on) {
    for (int n = 0; n < FX_MAX_OUTPUT_CHANNELS; ++n) {
      if (!(moduleControl.outputChannelMask & (1u << n))) continue;
      for (int32_t i = 0; i < BLOCK_SIZE; ++i) {
        ioTable[n][i] = 0.0;
      }
    }
    return;
  }

  for (int32_t i = 0; i < BLOCK_SIZE; ++i) {
    double ch0_in = ioTable[0][i];
    double ch1_in = ioTable[1][i];

    if (moduleControl.mute) {
      ch0_in = 0.0;
      ch1_in = 0.0;
    }

    // Ulazni gejnovi
    const double ch0_g = ch0_in * gain_ch0;
    const double ch1_g = ch1_in * gain_ch1;

    // Donja grana "pre-delay": (CH0 + CH1) -> -2 dB
    const double lower_pre = add_limited(ch0_g, ch1_g) * gain_lower;

    for (int n = 0; n < FX_MAX_OUTPUT_CHANNELS; ++n) {
      if (!(moduleControl.outputChannelMask & (1u << n))) {
        ioTable[n][i] = 0.0;
        continue;
      }

      // Upper: CH0 -> BPF -> -1.5 dB
      double upper = biquad_process(&bpfStates[n], ch0_g) * gain_upper;

      // Lower: opcioni delay (SCHn)
      double lower = lower_pre;
      if (moduleControl.schn[n]) {
        lower = delay_process(&delayStates[n], lower_pre);
      }

      // Output: upper + lower (limit)
      ioTable[n][i] = add_limited(upper, lower);
    }
  }
}

/* ----------------------------
 * Control setter
 * ---------------------------- */
void FX_setControlValue(uint32_t idx, uint8_t value) {
  // idx = 0 -> on
  // idx = 1 -> mute
  // idx = 2.. -> schn[0..FX_MAX_OUTPUT_CHANNELS-1]
  if (idx == 0) {
    moduleControl.on = (value != 0);
  } else if (idx == 1) {
    moduleControl.mute = (value != 0);
  } else {
    uint32_t schnIdx = idx - 2;
    if (schnIdx < FX_MAX_OUTPUT_CHANNELS) {
      moduleControl.schn[schnIdx] = (value != 0);
    }
  }
}