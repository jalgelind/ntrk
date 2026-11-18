// ntrk_mix -- the mixer's arithmetic. See ntrk_mix.h for the strip's shape, the
// effect plane and the reasoning behind them.
//
// A translation unit rather than a header because every function here is called
// once per *block* at most: the per-sample work is inside `mixer_render_add`'s
// own loops, so there is nothing for an inline to save and a call is amortised
// over a whole run. The per-sample primitives it uses stay inline, in
// ntrk_dsp.h, ntrk_fx_shape.h and ntrk_synth.h.
//
// This file may also be `#include`d into one translation unit of your own --
// that is what ntrk_unity.h does. Compile it separately or include it, not both.
//
// Public domain / CC0. Written for the no2 project.

#include "ntrk_mix.h"

#include <cmath>
#include <string.h>

namespace ntrk {
namespace mix {

int
slot_choice(float v, int n) {
  // Written so a NaN fails it: every comparison against one is false, and
  // `(int)` of a NaN is undefined behaviour.
  if (!(v > 0.f))
    return 0;
  int i = (int) (v * (float) n);
  return i >= n ? n - 1 : i;
}

float
slot_choice_param(int i, int n) {
  return ((float) i + 0.5f) / (float) n;
}

void
slot_set_kind(Slot *s, FxKind kind) {
  if (s == nullptr)
    return;
  // **The type does not make this redundant**: nothing stops a caller casting
  // a byte in, and an enum class holding a value it has no name for is exactly
  // the case this existed for. One test rather than two now, because the
  // underlying type is unsigned and there is no longer a below-zero to reject.
  if (kind > FxKind::kLimiter)
    kind = FxKind::kNone;   // an unknown kind is off, not a guess
  s->kind = kind;
  slot_hold(s);
  // Not `applied` itself: a slot whose parameters are all zero would match the
  // cleared array, the first apply would be skipped, and the new effect would
  // run on the old effect's coefficients.
  s->applied_kind = -1;
  fx::svf_reset(&s->svf[0]);
  fx::svf_reset(&s->svf[1]);
  fx::delay_reset(&s->delay);
  fx::reverb_reset(&s->reverb);
  s->lim_gain = 1.f;
}

bool
slot_filter_on(const Slot *s) {
  return s->param[1] > 0.f;
}

// How much of a shaper's input survives it. **Stored as the dry amount rather
// than as a wet/dry mix**, so that zero -- what every slot configured before
// this knob existed holds in `param[2]` -- is the fully wet shaper a send has
// always been. A mix knob would have needed a sentinel at zero instead, and a
// sentinel would have made a fully dry bypass the one setting it could not say.
//
// Clamped here rather than trusted: `param` is the caller's array and a NaN
// fails both comparisons, which lands on the wet path.
static float
slot_shape_dry(const Slot *s) {
  return s->param[2] > 0.f ? (s->param[2] < 1.f ? s->param[2] : 1.f) : 0.f;
}

float
slot_filter_sample(fx::Svf *f, FilterMode mode, float x) {
  switch (mode) {
    case FilterMode::kHighpass: return fx::svf_highpass(f, x);
    case FilterMode::kBandpass: return fx::svf_bandpass(f, x);
    default:              return fx::svf_lowpass(f, x);
  }
}

// 10^(db/20) without libm, for the limiter's coefficients: an octave count and
// a cubic for 2^f on [0,1) (within 0.01 dB), so the answer is the same bits on
// every platform, like the rest of this file.
static float
db_to_gain(float db) {
  float x = db * 0.166096405f;            // log2(10) / 20
  if (!(x > -24.f)) return 0.f;
  if (x > 24.f) x = 24.f;
  int n = (int) x;
  if ((float) n > x) --n;                 // floor, for negatives too
  const float f = x - (float) n;
  float y = 1.f + f * (0.695976f + f * (0.224494f + f * 0.0795301f));
  for (; n > 0; --n) y *= 2.f;
  for (; n < 0; ++n) y *= 0.5f;
  return y;
}

// The divisions a delay's Sync chooses between, in beats. Index 0 is off.
static const int kDelaySyncCount = 13;
static const float kDelaySyncBeats[kDelaySyncCount] = {
    0.f,    0.125f, 1.f / 6.f, 0.25f, 0.375f, 1.f / 3.f, 0.5f,
    0.75f,  2.f / 3.f, 1.f,    1.5f,  2.f,    4.f};
static const char *const kDelaySyncNames[kDelaySyncCount] = {
    "off", "1/32", "1/16T", "1/16", "1/16D", "1/8T", "1/8",
    "1/8D", "1/4T", "1/4", "1/4D", "1/2", "1/1"};

bool
fx_param_idle(FxKind kind, int param, const float *params) {
  return params != nullptr && kind == FxKind::kDelay && param == 0 &&
         slot_choice(params[5], kDelaySyncCount) != 0;
}

// A synced delay is a division of the tune's beat, capped at the line's
// length; off -- or no tempo to divide -- is the Time knob, as it always was.
static float
slot_delay_seconds(const Slot *s) {
  const int sync = slot_choice(s->param[5], kDelaySyncCount);
  if (!fx_param_idle(FxKind::kDelay, 0, s->param) || !(s->beat_seconds > 0.f))
    return s->param[0] * kSlotDelayMaxSeconds;
  const float t = kDelaySyncBeats[sync] * s->beat_seconds;
  return t < kSlotDelayMaxSeconds ? t : kSlotDelayMaxSeconds;
}

static const float kSlotLimiterRangeDb = 24.f;
static const float kSlotCeilingRangeDb = 12.f;

// 10 ms at 0, 1 s at 1, quadratic so the short end -- where it is heard --
// gets the travel.
static float
slot_limiter_release(float v) {
  return 0.01f + 0.99f * v * v;
}

// A peak limiter with no lookahead: instant attack (smoothing the way down
// would let the sample that asked for it through), a linear release (a
// one-pole towards unity stalls a few ulps short of it, so a slot that limited
// once would never again be the identity), and a clamp for the last ulp.
static void
slot_limit(Slot *s, float *l, float *r, int frames) {
  const float pre = s->lim_pre, ceil = s->lim_ceil, step = s->lim_step;
  float g = s->lim_gain;
  for (int i = 0; i < frames; ++i) {
    const float xl = l[i] * pre;
    const float xr = r != nullptr ? r[i] * pre : xl;
    float peak = std::fabs(xl);
    const float pr = std::fabs(xr);
    if (pr > peak) peak = pr;
    const float target = peak > ceil ? ceil / peak : 1.f;
    if (target < g) {
      g = target;
    } else {
      g += step;
      if (g > target) g = target;
    }
    float yl = xl * g;
    yl = yl > ceil ? ceil : (yl < -ceil ? -ceil : yl);
    l[i] = yl;
    if (r != nullptr) {
      float yr = xr * g;
      r[i] = yr > ceil ? ceil : (yr < -ceil ? -ceil : yr);
    }
  }
  s->lim_gain = g;
}

void
slot_apply_params(Slot *s, float rate) {
  // **The whole cost of a slot that nobody is automating.** `slot_process_*`
  // calls this every block, so an idle reverb re-derived every FDN shelf and Jot gain
  // and a predelay round trip a thousand times a second for a set of numbers
  // that had not moved. Bit-comparing floats is exactly right here: the
  // question is whether the setter would be handed the same bits, not whether
  // two parameters are close.
  if (s->applied_kind == (int) s->kind && s->applied_rate == rate &&
      s->applied_beat == s->beat_seconds &&
      memcmp(s->param, s->applied, sizeof s->param) == 0)
    return;
  s->applied_kind = (int) s->kind;
  s->applied_rate = rate;
  s->applied_beat = s->beat_seconds;
  memcpy(s->applied, s->param, sizeof s->param);

  // **This is where 0..1 becomes seconds and hertz.** The slot layer owns the
  // units because a `u8` in a pattern cannot carry them; `*_set` keeps its real
  // ones for a caller that reaches past this.
  switch (s->kind) {
    case FxKind::kFilter:
      if (slot_filter_on(s)) {
        // Exponential, through the plane's own curve, so equal steps of the
        // parameter are equal intervals -- a linear sweep in hertz crawls at
        // the bottom of the range and leaps at the top.
        const float hz = fxpl_to_cutoff(s->param[1] * 255.f);
        // Twice rather than copying svf[0] over svf[1]: `svf_set` writes the
        // coefficients and leaves `ic1`/`ic2` where they were, and a struct
        // copy would take the left channel's history with it every block.
        fx::svf_set(&s->svf[0], hz, s->param[2], rate);
        fx::svf_set(&s->svf[1], hz, s->param[2], rate);
      }
      break;
    case FxKind::kDelay:
      fx::delay_set(&s->delay, slot_delay_seconds(s), s->param[1],
                    s->param[2], s->param[3], s->param[4] > 0.5f);
      break;
    case FxKind::kLimiter: {
      const float threshold = db_to_gain(-kSlotLimiterRangeDb * s->param[0]);
      s->lim_ceil = db_to_gain(-kSlotCeilingRangeDb * s->param[1]);
      s->lim_pre = s->lim_ceil / threshold;
      const float release = slot_limiter_release(s->param[2]);
      s->lim_step = rate > 1.f ? 1.f / (release * rate) : 1.f;
      break;
    }
    case FxKind::kReverb: {
      // **Zero on one of the three late knobs means "as the five-knob call
      // derived it", not the bottom of its range.** They live in indices that
      // were spare, so every slot configured before they existed holds zero
      // there and must keep the reverb it had -- the same rule, and the same
      // reason, as a cutoff of zero being off rather than 20 Hz.
      float decay = 0.f, damping_lf = 0.f, diffusion = 0.f;
      fx::reverb_derived(s->param[0], &decay, &damping_lf, &diffusion);
      fx::reverb_set_full(&s->reverb, s->param[0],
                          s->param[5] > 0.f ? s->param[5] : decay,
                          s->param[1],
                          s->param[6] > 0.f ? s->param[6] : damping_lf,
                          s->param[7] > 0.f ? s->param[7] : diffusion,
                          s->param[2] * kSlotPredelayMaxSeconds, s->param[3],
                          s->param[4]);
      break;
    }
    default:
      break;      // FxKind::kNone and FxKind::kShape hold no coefficients
  }
}

void
slot_process_stereo(Slot *s, float *l, float *r, int frames, float rate) {
  if (s == nullptr || l == nullptr || r == nullptr || frames <= 0)
    return;
  if (s->kind == FxKind::kNone)
    return;                         // the bypass: not one sample is touched

  slot_apply_params(s, rate);

  switch (s->kind) {
    case FxKind::kShape: {
      // `slot_choice` returns 0..n-1 for any float including a NaN, so the
      // cast is bounded by its second argument rather than by trust.
      const fx::ShapeKind kind = (fx::ShapeKind) slot_choice(s->param[0], 4);
      const float drive = s->param[1];
      const float dry = slot_shape_dry(s);
      // **Branched, not blended at a gain of zero**, because the identity gains
      // are not the identity: `0.f * x` is a NaN for an infinite input and
      // carries x's sign for a finite one, so `-0.0f + 0.0f` would turn a
      // negative zero positive. The fully wet path is what it always was, bit
      // for bit, which is what a fingerprint blessed before this knob rests on.
      if (dry <= 0.f) {
        for (int i = 0; i < frames; ++i) {
          l[i] = fx::shape_sample(kind, l[i], drive);
          r[i] = fx::shape_sample(kind, r[i], drive);
        }
        break;
      }
      const float wet = 1.f - dry;
      for (int i = 0; i < frames; ++i) {
        l[i] = dry * l[i] + wet * fx::shape_sample(kind, l[i], drive);
        r[i] = dry * r[i] + wet * fx::shape_sample(kind, r[i], drive);
      }
      break;
    }
    case FxKind::kFilter: {
      if (!slot_filter_on(s))
        break;
      const FilterMode mode = (FilterMode) slot_choice(s->param[0], 3);
      for (int i = 0; i < frames; ++i) {
        l[i] = slot_filter_sample(&s->svf[0], mode, l[i]);
        r[i] = slot_filter_sample(&s->svf[1], mode, r[i]);
      }
      break;
    }
    case FxKind::kDelay:
      fx::delay_process(&s->delay, l, r, frames);
      break;
    case FxKind::kReverb:
      fx::reverb_process(&s->reverb, l, r, frames);
      break;
    case FxKind::kLimiter:
      slot_limit(s, l, r, frames);
      break;
    default:
      break;
  }
}

void
slot_process_mono(Slot *s, float *m, int frames, float rate) {
  if (s == nullptr || m == nullptr || frames <= 0)
    return;
  if (s->kind == FxKind::kNone || !slot_kind_insertable(s->kind))
    return;

  slot_apply_params(s, rate);

  if (s->kind == FxKind::kLimiter) {
    slot_limit(s, m, nullptr, frames);
    return;
  }

  if (s->kind == FxKind::kShape) {
    const fx::ShapeKind kind = (fx::ShapeKind) slot_choice(s->param[0], 4);
    const float drive = s->param[1];
    const float dry = slot_shape_dry(s);
    if (dry <= 0.f) {           // see slot_process_stereo for why it branches
      for (int i = 0; i < frames; ++i)
        m[i] = fx::shape_sample(kind, m[i], drive);
      return;
    }
    const float wet = 1.f - dry;
    for (int i = 0; i < frames; ++i)
      m[i] = dry * m[i] + wet * fx::shape_sample(kind, m[i], drive);
    return;
  }

  if (!slot_filter_on(s))
    return;
  const FilterMode mode = (FilterMode) slot_choice(s->param[0], 3);
  for (int i = 0; i < frames; ++i)
    m[i] = slot_filter_sample(&s->svf[0], mode, m[i]);
}

float
voice_filter_sample(fx::Svf *f, int type, float x) {
  switch (type) {
    case 1:  return fx::svf_highpass(f, x);
    case 2:  return fx::svf_bandpass(f, x);
    case 3: {
      const float bp = fx::svf_bandpass(f, x);
      return x - f->k * bp;
    }
    default: return fx::svf_lowpass(f, x);
  }
}

float
fxpl_clamp(float v) {
  return v < 0.f ? 0.f : (v > 255.f ? 255.f : v);
}

float
fxpl_to_pan(float v) {
  return pan_from_byte(v);
}

float
fxpl_to_gain(float v) {
  return v * (1.f / 128.f);
}

float
fxpl_to_unit(float v) {
  return v * (1.f / 255.f);
}

// 20 Hz to 20 kHz across the parameter's whole range, exponential so equal
// steps are equal intervals.
//
// **A table rather than std::pow, for the reason `svf_set` reads a tan table
// rather than calling tan**: this project pins reference hashes over rendered
// audio and libm is not bit-identical between Apple's and musl's. Sixteen
// segments of five eighths of an octave each; a chord across one sits at worst
// 2.3% under the curve, a quarter of a semitone of cutoff. It is monotonic,
// which is the property a slide actually depends on.
const float kFxplCutoffHz[17] = {
  20.0000f,    30.7985f,    47.4275f,    73.0348f,   112.4683f,
  173.1929f,  266.7043f,   410.7050f,   632.4555f,   973.9351f,
  1499.7884f, 2309.5640f,  3556.5588f,  5476.8393f, 8433.9301f,
  12987.6326f, 20000.0000f
};

float
fxpl_to_cutoff(float v) {
  const float x = fxpl_clamp(v) * (16.f / 255.f);
  int i = (int) x;
  if (i > 15)
    i = 15;                       // the last knot is an endpoint, not a segment
  const float f = x - (float) i;
  return kFxplCutoffHz[i] + (kFxplCutoffHz[i + 1] - kFxplCutoffHz[i]) * f;
}

int
fxpl_slide_index(int cmd) {
  switch (cmd) {
    case kFxplPanSlide:    return kFxplPan;
    case kFxplGainSlide:   return kFxplGain;
    case kFxplCutoffSlide: return kFxplCutoff;
    case kFxplResSlide:    return kFxplRes;
    default: break;
  }
  if (cmd >= kFxplSendSlide && cmd < kFxplSendSlide + kSends)
    return kFxplSend + (cmd - kFxplSendSlide);
  return -1;
}

// Master FX 1..3 as an index into `Mixer::master_fx`, or -1 for any other id.
static int
slot_master_index(int slot) {
  return slot == kSlotMaster ? 0 : slot == kSlotMaster2 ? 1 : slot == kSlotMaster3 ? 2 : -1;
}

bool
slot_is_global(int slot) {
  return macro_slot_is_global(slot);
}

bool
fxpl_slot_decode(int cmd, int *slot, int *param, bool *slide) {
  if (cmd < kFxplSlotSet || cmd >= kFxplSlotEnd)
    return false;
  const int at = (cmd - kFxplSlotSet) & 0x3f;
  *slide = cmd >= kFxplSlotSlide;
  *slot = at >> 3;
  *param = at & 7;
  return true;
}

Slot *
slot_at(Mixer *mx, int slot, int channel) {
  if (slot >= kSlotSend && slot < kSlotSend + kSends)
    return &mx->send[slot - kSlotSend];
  const int m = slot_master_index(slot);
  if (m >= 0)
    return &mx->master_fx[m];
  if (slot == kSlotInsert && channel >= 0 && channel < kMaxChannels)
    return &mx->insert[channel];
  return nullptr;                   // an insert with no lane
}

int
slot_delta_row(int slot, int channel) {
  if (slot >= kSlotSend && slot < kSlotSend + kSends)
    return slot - kSlotSend;
  const int m = slot_master_index(slot);
  if (m >= 0)
    return kSends + m;
  if (slot == kSlotInsert && channel >= 0 && channel < kMaxChannels)
    return kMixrFxSlots + channel;
  return -1;
}

int
slot_delta_row_slot(int row, int *channel) {
  *channel = -1;
  if (row < kSends)
    return kSlotSend + row;
  if (row < kMixrFxSlots) {
    static const int ids[kMixrMasterSlots] = {kSlotMaster, kSlotMaster2, kSlotMaster3};
    return ids[row - kSends];
  }
  *channel = row - kMixrFxSlots;
  return kSlotInsert;
}

// A normalised parameter never leaves 0..1: a slide that ran off the end would
// come back as a shaper kind out of range or a mix above unity, and the clamp
// is what makes "what the float means is the slot's business" safe to say.
static float
slot_clamp(float v) {
  return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

// The plane's parameter byte in the slot's own space. A set is 0..255 across
// the whole range; a slide is the same step signed, so one command goes both
// ways and a full sweep is two ticks at the extreme -- exactly the resolution
// every other slide in the plane has.
static float
slot_from_param(int param) {
  return (float) param * (1.f / 255.f);
}

void
mixer_pan_gains(const Player *player, bool stereo, float *gain_l,
                float *gain_r) {
  player_pan_gains(player, stereo, gain_l, gain_r);
}

// **The mixer's own headroom, which happens to be the number `render_add`
// uses.** Eight channels at full tilt reach 8.0 and four reach 4.0, so the
// master sum needs scaling down whatever else is in the chain. It is 0.25 here
// so that a mixer at `master_gain == player->gain` is exactly as loud as the
// player's own renderer -- swapping one for the other must not change the
// level of the music. It is not a borrowing: nothing keeps the two in step, and
// if `render_add` ever retunes its own, this stays where it is.
const float kHeadroom = 0.25f;

// **And the hard clip is deliberately not reused.** `render_add` clamps each
// bus to +-1 after the gain; a soft knee is what keeps an over from sounding
// like one, and a hard clip in front of it would leave the knee nothing to do.

// Full scale. **A guard, not the loudness stage**: that is a FxKind::kLimiter in
// the master slot, whose ceiling reaches -12..0 dB -- so the clipper sits above
// everything a limiter would let through and touches none of it, rather than
// reshaping a limited master a second time.
const float kClipCeiling = 1.f;

// Where the knee starts, -1 dBFS. Below this a sample passes untouched, which is
// what makes "no effects" provably the pan and gain path alone rather than
// merely inaudibly close to it -- and what a limiter's default -1.2 dB ceiling
// stays under.
const float kClipKnee = 0.891250938f;

float
clip_curve(float magnitude) {
  if (magnitude <= kClipKnee)
    return magnitude;
  const float range = kClipCeiling - kClipKnee;
  return kClipKnee + range * fx::soft_clip((magnitude - kClipKnee) / range);
}

float
clip_ceil(float x) {
  if (x > kClipCeiling)
    return kClipCeiling;
  return x < -kClipCeiling ? -kClipCeiling : x;
}

namespace {

// The loudest magnitude in a run, both channels.
float
run_peak(const float *l, const float *r, int run) {
  float peak = 0.f;
  for (int i = 0; i < run; ++i) {
    const float a = l[i] < 0.f ? -l[i] : l[i];
    if (a > peak)
      peak = a;
    const float b = r[i] < 0.f ? -r[i] : r[i];
    if (b > peak)
      peak = b;
  }
  return peak;
}

// A peak with a release: the loudest of what just arrived and what is left of
// what was there. **The release is what lets a host sample this slower than the
// block rate** -- at 512 frames a block runs about every 12 ms and a UI looks
// about every 16, so without one a transient would land in a block nobody read.
void
peak_hold(float *held, float peak, float run_secs) {
  const float fell = *held * std::pow(10.f, -Mixer::kPeakFallDbPerSec * run_secs / 20.f);
  *held = peak > fell ? peak : fell;
}

}  // namespace

void
mixer_reset(Mixer *mx) {
  if (mx == nullptr)
    return;
  // **`slot_revert` before `slot_set_kind`, and the order is the whole point.**
  // `slot_set_kind` takes `param` as the configuration, so on a mixer the plane
  // has been automating it would take the automation instead -- and this call
  // keeps settings. Reverting first makes the pair a no-op for a slot nobody
  // has moved and a restore for one somebody has.
  for (int c = 0; c < kMaxChannels; ++c) {
    slot_revert(&mx->insert[c]);
    slot_set_kind(&mx->insert[c], mx->insert[c].kind);
    for(int nc=0;nc<kMaxNoteColumns;++nc) {
      const int vi=nc ? kMaxChannels+c*3+nc-1 : c;
    fx::svf_reset(&mx->voice_filter[vi]);
    fx::svf_reset(&mx->voice_filter_r[vi]);
    mx->voice_pos[vi] = 0.0;
    mx->voice_age[vi] = 0u;
    }
  }
  for (int s = 0; s < kSends; ++s) {
    slot_revert(&mx->send[s]);
    slot_set_kind(&mx->send[s], mx->send[s].kind);
  }
  for (int m = 0; m < kMixrMasterSlots; ++m) {
    slot_revert(&mx->master_fx[m]);
    slot_set_kind(&mx->master_fx[m], mx->master_fx[m].kind);
  }
  // Every tail is gone, so every meter is empty. Left to the release it would
  // fall from wherever the last tune left it, which reads as a bus still
  // running after the thing feeding it was dropped.
  for (int i = 0; i < kMixrSlots; ++i)
    mx->slot_peak[i] = 0.f;
  // The plane re-seeds itself from the knobs on the next tick rather than being
  // cleared to defaults here: those knobs are settings, and this call keeps
  // settings.
  mx->fxpl_synced = false;
  // A queued external input is NOT a setting -- it is an invocation that has not
  // happened yet, and a reset is where the caller says the last tune is over.
  // Carried across, it would fire on the first row of whatever comes next, at a
  // macro index that means something else there.
  mx->macro_pending = 0u;
}

// ---- MIXR ------------------------------------------------------------------

Slot *
mixr_slot_at(Mixer *mx, int index) {
  if (mx == nullptr || index < 0 || index >= kMixrFxSlots)
    return nullptr;
  return index < kSends ? &mx->send[index] : &mx->master_fx[index - kSends];
}

namespace {

// Q12 both ways, saturating rather than wrapping: a gain past the field's reach
// comes back at the ceiling, which is wrong by a knowable amount. A wrap would
// come back near zero and read as a bug in the mixer.
uint16_t
mixr_q12(float v) {
  if (!(v > 0.f))                       // and NaN, which fails every compare
    return 0u;
  const float q = v * (float) kMixrQUnit + 0.5f;
  return q >= 65535.f ? (uint16_t) 65535 : (uint16_t) q;
}

// A slot parameter is normalised 0..1 over the whole u16. 65535 rather than
// 65536 so that 1.0 survives the round trip exactly, which matters: a send's
// `mix` sits at exactly 1 -- all wet -- and a send that came back at 0.99998
// would be a dry copy of the channel arriving a few samples late.
uint16_t
mixr_unit(float v) {
  if (!(v > 0.f))
    return 0u;
  return v >= 1.f ? (uint16_t) 65535 : (uint16_t) (v * 65535.f + 0.5f);
}

// A stored channel pan: 0 is instrument fallback, 1..255 is -1..+1 with 128 the centre, so
// centre is exact both ways and the byte never lands on the 0 that means something else.
uint8_t
pan_to_stored(float pan) {
  const float p = pan < -1.f ? -1.f : (pan > 1.f ? 1.f : (pan == pan ? pan : 0.f));
  const float b = 128.f + p * 127.f;
  return (uint8_t) (b < 1.f ? 1.f : b + 0.5f);
}

float
pan_from_stored(uint8_t b) {
  return ((float) b - 128.f) * (1.f / 127.f);
}

}  // namespace

namespace {

// Whether a block is one `mixer_config_read` would accept. **Asked before every
// read below**, so an editor cannot draw a value out of a file the player will
// refuse whole -- which would describe a mixer nobody can hear.
bool
config_readable(const uint8_t *block) {
  if (block == nullptr)
    return false;
  // One layout: `module_load` refuses any other, so an accessor never asks which.
  if (ntrk::read_u16(block) != (uint16_t) kMixrVersion ||
      ntrk::read_u16(block + 2) != (uint16_t) kMixrSlots)
    return false;
  for (int i = 0; i < kMixrSlots; ++i)
    if (block[kMixrHeaderBytes + i * kMixrSlotBytes] > (uint8_t) FxKind::kLimiter)
      return false;
  // The later regions: every kind this build has, every output naming the master or a send, a send's
  // output only ever a HIGHER send (the ordering is the whole cycle check), and a mode that is
  // Send or Bus. A block that breaks one is a mixer the player cannot build, refused whole.
  for (int i = 0; i < kMixrMasterSlots - 1; ++i)
    if (block[kMixrMasterFxAt + i * kMixrSlotBytes] > (uint8_t) FxKind::kLimiter)
      return false;
  for (int c = 0; c < kMaxChannels; ++c) {
    if (!slot_kind_insertable((FxKind) block[kMixrInsertAt + c * kMixrSlotBytes]) ||
        block[kMixrOutputAt + c] > (uint8_t) kSends)
      return false;
  }
  for (int s = 0; s < kSends; ++s) {
    const uint8_t out = block[kMixrSendOutputAt + s];
    if ((out != 0u && (int) out <= s + 1) || out > (uint8_t) kSends ||
        block[kMixrSendModeAt + s] > 1u)
      return false;
  }
  return true;
}

}  // namespace

// An effect slot's record -- kind, reserved, eight u16 parameters -- or null where the block is
// unreadable or `slot` names none. **The one place the effect-slot numbering meets the layout**:
// 0..4 are the slot table (the sends, then master FX 1), 5..6 the master FX 2, 3 region.
static uint8_t *
config_slot_record(uint8_t *block, int slot) {
  if (!config_readable(block) || slot < 0 || slot >= kMixrFxSlots)
    return nullptr;
  if (slot < kMixrSlots)
    return block + kMixrHeaderBytes + slot * kMixrSlotBytes;
  return block + kMixrMasterFxAt + (slot - kMixrSlots) * kMixrSlotBytes;
}

static const uint8_t *
config_slot_record(const uint8_t *block, int slot) {
  return config_slot_record(const_cast<uint8_t *>(block), slot);
}

// A channel's insert record, the same shape as a slot's.
static uint8_t *
config_insert_record(uint8_t *block, int channel) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return nullptr;
  return block + kMixrInsertAt + channel * kMixrSlotBytes;
}

static const uint8_t *
config_insert_record(const uint8_t *block, int channel) {
  return config_insert_record(const_cast<uint8_t *>(block), channel);
}

static float
record_param(const uint8_t *r, int param) {
  if (r == nullptr || param < 0 || param >= kMixrSlotParams)
    return 0.f;
  return (float) ntrk::read_u16(r + 2 + param * 2) / 65535.f;
}

FxKind
config_slot_kind(const uint8_t *block, int slot) {
  const uint8_t *r = config_slot_record(block, slot);
  return r != nullptr ? (FxKind) r[0] : FxKind::kNone;
}

float
config_slot_param(const uint8_t *block, int slot, int param) {
  return record_param(config_slot_record(block, slot), param);
}

bool
slot_kind_insertable(FxKind kind) {
  // **The kinds that hold no tank.** A reverb or a delay per channel would be sixteen tanks and
  // sixteen lines -- megabytes -- for a strip; the kinds left are the ones whose whole state is a
  // few floats in the `Slot` itself. `kNone` is insertable: it is how an insert is switched off.
  return kind == FxKind::kNone || kind == FxKind::kShape || kind == FxKind::kFilter ||
         kind == FxKind::kLimiter;
}

FxKind
config_channel_insert_kind(const uint8_t *block, int channel) {
  const uint8_t *r = config_insert_record(block, channel);
  return r != nullptr ? (FxKind) r[0] : FxKind::kNone;
}

float
config_channel_insert_param(const uint8_t *block, int channel, int param) {
  return record_param(config_insert_record(block, channel), param);
}

void
config_set_channel_insert_kind(uint8_t *block, int channel, FxKind kind) {
  uint8_t *r = config_insert_record(block, channel);
  if (r == nullptr || !slot_kind_insertable(kind))
    return;
  r[0] = (uint8_t) kind;
}

void
config_set_channel_insert_param(uint8_t *block, int channel, int param, float v) {
  uint8_t *r = config_insert_record(block, channel);
  if (r == nullptr || param < 0 || param >= kMixrSlotParams)
    return;
  ntrk::write_u16(r + 2 + param * 2, mixr_unit(v));
}

float
config_channel_volume(const uint8_t *block, int channel) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return 1.f;
  return (float) ntrk::read_u16(block + kMixrVolumeAt + channel * 2) / (float) kMixrQUnit;
}

void
config_set_channel_volume(uint8_t *block, int channel, float v) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return;
  ntrk::write_u16(block + kMixrVolumeAt + channel * 2, mixr_q12(v));
}

bool
config_channel_pan_explicit(const uint8_t *block, int channel) {
  return config_readable(block) && channel >= 0 && channel < kMaxChannels &&
         block[kMixrPanAt + channel] != 0u;
}

float
config_channel_pan(const uint8_t *block, int channel) {
  if (!config_channel_pan_explicit(block, channel))
    return 0.f;
  return pan_from_stored(block[kMixrPanAt + channel]);
}

void
config_set_channel_pan(uint8_t *block, int channel, float pan) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return;
  block[kMixrPanAt + channel] = pan_to_stored(pan);
}

void
config_clear_channel_pan(uint8_t *block, int channel) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return;
  block[kMixrPanAt + channel] = 0u;
}

int
config_channel_output(const uint8_t *block, int channel) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return 0;
  return (int) block[kMixrOutputAt + channel];
}

void
config_set_channel_output(uint8_t *block, int channel, int output) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels || output < 0 ||
      output > kSends)
    return;
  // Only into a Bus: a Send takes taps, not a whole channel -- see `SendMode`.
  if (output > 0 && config_send_mode(block, output - 1) != SendMode::kBus)
    return;
  block[kMixrOutputAt + channel] = (uint8_t) output;
}

int
config_send_output(const uint8_t *block, int send) {
  if (!config_readable(block) || send < 0 || send >= kSends)
    return 0;
  return (int) block[kMixrSendOutputAt + send];
}

void
config_set_send_output(uint8_t *block, int send, int output) {
  if (!config_readable(block) || send < 0 || send >= kSends || output < 0 || output > kSends)
    return;
  if (output != 0 && output <= send + 1)
    return;                          // only ever a higher send: the order is the cycle check
  block[kMixrSendOutputAt + send] = (uint8_t) output;
}

bool
config_send_runs(const uint8_t *block, int send) {
  return config_readable(block) && send >= 0 && send < kSends &&
         send_runs(config_slot_kind(block, send), config_send_mode(block, send));
}

SendMode
config_send_mode(const uint8_t *block, int send) {
  if (!config_readable(block) || send < 0 || send >= kSends)
    return SendMode::kSend;
  return (SendMode) block[kMixrSendModeAt + send];
}

void
config_set_send_mode(uint8_t *block, int send, SendMode mode) {
  if (!config_readable(block) || send < 0 || send >= kSends ||
      (mode != SendMode::kSend && mode != SendMode::kBus))
    return;
  block[kMixrSendModeAt + send] = (uint8_t) mode;
}

// A send level's byte, or null where the arguments do not name one.
static const uint8_t *
config_level_at(const uint8_t *block, int channel, int send) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels || send < 0 ||
      send >= kMixrSends)
    return nullptr;
  return block + kMixrSendLevelsAt + (size_t) channel * kMixrSends + send;
}

float
config_send_level(const uint8_t *block, int channel, int send) {
  const uint8_t *at = config_level_at(block, channel, send);
  return at != nullptr ? (float) *at / 255.f : 0.f;
}

void
config_set_send_level(uint8_t *block, int channel, int send, float v) {
  const uint8_t *at = config_level_at(block, channel, send);
  if (at == nullptr)
    return;
  const float c = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
  // Rounded rather than truncated, so a level read back is the level set to within half a
  // step -- a truncating write makes 1.0 read as 254/255 and a fader that never reaches unity.
  *const_cast<uint8_t *>(at) = (uint8_t) (c * 255.f + 0.5f);
}

// A return level's byte, or null where the slot does not name one.
static const uint8_t *
config_return_at(const uint8_t *block, int slot) {
  if (!config_readable(block) || slot < 0 || slot >= kMixrSlots)
    return nullptr;
  return block + kMixrReturnsAt + slot;
}

float
config_return_level(const uint8_t *block, int slot) {
  const uint8_t *at = config_return_at(block, slot);
  // Unity for a block that cannot be read, as the default block has it.
  return at != nullptr ? (float) *at / 255.f : 1.f;
}

void
config_set_return_level(uint8_t *block, int slot, float v) {
  const uint8_t *at = config_return_at(block, slot);
  if (at == nullptr)
    return;
  const float c = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
  *const_cast<uint8_t *>(at) = (uint8_t) (c * 255.f + 0.5f);
}

float
config_master_gain(const uint8_t *block) {
  if (!config_readable(block))
    return 1.f;
  return (float) ntrk::read_u16(block + 4) / (float) kMixrQUnit;
}

float
config_width(const uint8_t *block) {
  if (!config_readable(block))
    return 1.f;
  return (float) ntrk::read_u16(block + 6) / (float) kMixrQUnit;
}

bool
config_init(uint8_t *block) {
  if (block == nullptr)
    return false;
  // `ntrk::mix_default` is this same byte layout — unity gain, unity width,
  // unity returns, so "I added a mixer and the sound went away" never happens
  // — kept in `ntrk_types.h` because that is the end `Module`'s own
  // constructor can see. One writer of the default, not two.
  ntrk::mix_default(block);
  return true;
}

void
config_set_slot_kind(uint8_t *block, int slot, FxKind kind) {
  uint8_t *r = config_slot_record(block, slot);
  // The same ceiling `config_readable` enforces, so a set can never leave a
  // block this file would then refuse to read back.
  if (r == nullptr || (uint8_t) kind > (uint8_t) FxKind::kLimiter)
    return;
  r[0] = (uint8_t) kind;
}

void
config_set_slot_param(uint8_t *block, int slot, int param, float v) {
  uint8_t *r = config_slot_record(block, slot);
  if (r == nullptr || param < 0 || param >= kMixrSlotParams)
    return;
  ntrk::write_u16(r + 2 + param * 2, mixr_unit(v));
}

void
config_set_master_gain(uint8_t *block, float v) {
  if (!config_readable(block))
    return;
  ntrk::write_u16(block + 4, mixr_q12(v));
}

void
config_set_width(uint8_t *block, float v) {
  if (!config_readable(block))
    return;
  ntrk::write_u16(block + 6, mixr_q12(v));
}

// A saved slot record into a live slot. **A kind change resets the effect; anything else does
// not** -- a live edit arrives here once per drag event, and resetting on each cut every reverb
// tail and every filter's and limiter's state mid-note. Parameters first, then the kind or
// `slot_hold`, so `base` is the configuration either way (see the header).
static void
mixr_slot_take(Slot *slot, const uint8_t *r) {
  for (int k = 0; k < kMixrSlotParams; ++k)
    slot->param[k] = (float) ntrk::read_u16(r + 2 + k * 2) / 65535.f;
  if ((FxKind) r[0] != slot->kind)
    slot_set_kind(slot, (FxKind) r[0]);
  else
    slot_hold(slot);
}

bool
mixer_config_read(Mixer *mx, const uint8_t *block) {
  if (mx == nullptr || block == nullptr)
    return false;
  const uint8_t *p = block;
  // **Everything is checked before anything is written.** A block naming an
  // effect this build does not have is refused whole rather than applied as far
  // as it parsed -- half a mixer is a tune that plays, sounds wrong, and says
  // nothing about why. `config_readable` is the one answer to "would this load".
  if (!config_readable(p))
    return false;

  mx->master_gain = (float) ntrk::read_u16(p + 4) / (float) kMixrQUnit;
  mx->width = (float) ntrk::read_u16(p + 6) / (float) kMixrQUnit;

  for (int i = 0; i < kMixrFxSlots; ++i)
    mixr_slot_take(mixr_slot_at(mx, i), config_slot_record(p, i));

  // The send levels: without them a slot carries an effect nothing feeds. They go where the plane's own command writes, so the block is the
  // starting state and an automation moves from it.
  for (int c = 0; c < kMaxChannels; ++c)
    for (int t = 0; t < kMixrSends; ++t)
      mx->send_level[c][t] = (float) p[kMixrSendLevelsAt + (size_t) c * kMixrSends + t] / 255.f;
  for (int i = 0; i < kMixrSlots; ++i)
    mx->return_level[i] =
        (float) p[kMixrReturnsAt + i] / 255.f;

  // The channel strip. The inserts go through the same parameters-then-kind order as the slots.
  for (int c = 0; c < kMaxChannels; ++c) {
    mx->channel_volume[c] = config_channel_volume(p, c);
    // **Only a pan that CHANGED is pushed into the player**, on the next run. A live edit of
    // anything else must not snap every channel back to its stored pan over the pattern's own
    // `8xx`; a start/seek re-seeds before sequencing via pan_epoch.
    if (p[kMixrPanAt + c] != mx->channel_pan[c])
      mx->strip_pan_dirty = (uint16_t) (mx->strip_pan_dirty | (1u << c));
    mx->channel_pan[c] = p[kMixrPanAt + c];
    mx->channel_output[c] = p[kMixrOutputAt + c];
    mixr_slot_take(&mx->insert[c], config_insert_record(p, c));
  }
  for (int s = 0; s < kSends; ++s) {
    mx->send_output[s] = p[kMixrSendOutputAt + s];
    mx->send_mode[s] = (SendMode) p[kMixrSendModeAt + s];
  }
  return true;
}

void
mixer_config_write(const Mixer *mx, uint8_t *block) {
  if (mx == nullptr || block == nullptr)
    return;
  uint8_t *p = block;
  mix_default(p);                   // the defaults, then everything the mixer holds
  ntrk::write_u16(p + 2, (uint16_t) kMixrSlots);
  ntrk::write_u16(p + 4, mixr_q12(mx->master_gain));
  ntrk::write_u16(p + 6, mixr_q12(mx->width));

  for (int i = 0; i < kMixrFxSlots; ++i) {
    uint8_t *r = config_slot_record(p, i);
    const Slot *slot = mixr_slot_at(const_cast<Mixer *>(mx), i);
    r[0] = (uint8_t) slot->kind;
    // **`base`, not `param`.** `param` is where a slide currently stands, so
    // saving mid-automation would bake the tune's own movement into its
    // starting state and the next load would begin somewhere else.
    for (int k = 0; k < kMixrSlotParams; ++k)
      ntrk::write_u16(r + 2 + k * 2, mixr_unit(slot->base[k]));
  }

  // The send levels, so a mixer written out and read back feeds the same channels into the
  // same sends. Rounded rather than truncated, for the reason `config_set_send_level` gives:
  // a truncating write makes unity read back as 254/255.
  for (int c = 0; c < kMaxChannels; ++c)
    for (int t = 0; t < kMixrSends; ++t) {
      const float v = mx->send_level[c][t];
      const float cl = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
      p[kMixrSendLevelsAt + (size_t) c * kMixrSends + t] = (uint8_t) (cl * 255.f + 0.5f);
    }
  for (int i = 0; i < kMixrSlots; ++i) {
    const float v = mx->return_level[i];
    const float cl = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
    p[kMixrReturnsAt + i] = (uint8_t) (cl * 255.f + 0.5f);
  }

  for (int c = 0; c < kMaxChannels; ++c) {
    ntrk::write_u16(p + kMixrVolumeAt + c * 2, mixr_q12(mx->channel_volume[c]));
    p[kMixrPanAt + c] = mx->channel_pan[c];
    p[kMixrOutputAt + c] = mx->channel_output[c];
    uint8_t *r = config_insert_record(p, c);
    // An insert this build would refuse to read back is written as off, not as a block the
    // reader rejects whole.
    r[0] = slot_kind_insertable(mx->insert[c].kind) ? (uint8_t) mx->insert[c].kind : 0u;
    for (int k = 0; k < kMixrSlotParams; ++k)
      ntrk::write_u16(r + 2 + k * 2, mixr_unit(mx->insert[c].base[k]));
  }
  for (int s = 0; s < kSends; ++s) {
    p[kMixrSendOutputAt + s] = mx->send_output[s];
    p[kMixrSendModeAt + s] = (uint8_t) mx->send_mode[s];
  }
}

void
fxpl_clear_commands(Mixer *mx) {
  for (int c = 0; c < kMaxChannels; ++c) {
    for (int i = 0; i < kFxplCmdCount; ++i)
      mx->fxpl_mem[c][i] = 0;
    for (int col = 0; col < kMaxFxColumns; ++col) {
      mx->fxpl_cmd[c][col] = 0;
      mx->fxpl_param[c][col] = 0;
    }
  }
  // Meta lanes must not fire another delta after their row or transport ends.
  for (int t = 0; t < kMaxMetaColumns; ++t) {
    mx->fxpl_meta_cmd[t] = 0;
    mx->fxpl_meta_param[t] = 0;
  }
}

void
fxpl_sync(Mixer *mx, const Player *player) {
  for (int c = 0; c < kMaxChannels; ++c) {
    mx->fxpl_val[c][kFxplPan] = fxpl_clamp(128.f + player->pan[c] * 127.f);
    mx->fxpl_val[c][kFxplGain] = fxpl_clamp(mx->master_gain * 128.f);
    // Wide open, so a bare resonance command cannot silently close a filter
    // nobody asked to close.
    mx->fxpl_val[c][kFxplCutoff] = 255.f;
    mx->fxpl_val[c][kFxplRes] = 0.f;
    for (int s = 0; s < kSends; ++s)
      mx->fxpl_val[c][kFxplSend + s] = fxpl_clamp(mx->send_level[c][s] * 255.f);
    mx->fxpl_type[c] = 0;
    mx->fxpl_filter[c] = false;
  }
  fxpl_clear_commands(mx);
  // **And every slot goes back to its configuration**, which is the whole
  // reason `Slot::base` exists. The values above re-seed from the knobs they
  // write -- `player->pan`, `master_gain`, `send_level` -- and a slot parameter
  // has no such knob to read back from, so without this a pattern that touched
  // one would keep it for good and a seek backwards would not undo it.
  for (int c = 0; c < kMaxChannels; ++c)
    slot_revert(&mx->insert[c]);
  for (int s = 0; s < kSends; ++s)
    slot_revert(&mx->send[s]);
  for (int m = 0; m < kMixrMasterSlots; ++m)
    slot_revert(&mx->master_fx[m]);
  mx->fxpl_synced = true;
}

void
fxpl_write(Mixer *mx, Player *player, int c, int index) {
  const float v = mx->fxpl_val[c][index];
  if (index == kFxplPan)
    player_set_pan(player, c, fxpl_to_pan(v));
  else if (index == kFxplGain)
    mx->master_gain = fxpl_to_gain(v);
  else if (index >= kFxplSend)
    mx->send_level[c][index - kFxplSend] = fxpl_to_unit(v);
}

// The value a target lands on, and it is deliberately not one line.
//
// **The arithmetic is i32 and reaches `fxpl_val` through a single cast.** An
// 8.8 scale times a u8 input is a five-digit number before the offset is even
// added -- unity, 0x0100, times an input of 255 is 65280 -- so an i16
// intermediate wraps and a loud macro goes silent at an arbitrary input rather
// than saturating at the top. Doing the scaling in float instead would cost the
// library its ARM64/wasm render identity, which is a *measured* property here
// (tools/check_ntrk_crosstarget.sh) and not an aspiration.
//
// Both scale and offset are 8.8, so one divide by 256 puts the pair back into
// the command's own 0..255 parameter space. Division rather than a shift: a
// right shift of a negative value is implementation-defined, and this number
// must not vary by target.
static int32_t
macro_value(const MacroTarget &mt, int input) {
  return ((int32_t) mt.scale * (int32_t) input + (int32_t) mt.offset) / 256;
}

void
fxpl_macro(Mixer *mx, Player *player, const Macro *mac, int input,
           FxplDeltas *deltas) {
  const Module *m = player->module;
  // Absolute macros are sets and belong to a row's first tick; delta macros are
  // slides and belong to the ticks after it. One call per half of the tick, and
  // the half this macro does not belong to returns here.
  const bool is_delta = (mac->flags & kMacroDelta) != 0u;
  if (is_delta != (deltas != nullptr))
    return;

  for (int k = 0; k < (int) mac->target_count; ++k) {
    const MacroTarget &mt = mac->targets[k];
    const int32_t value = macro_value(mt, input);
    const int32_t clamped = value < 0 ? 0 : (value > 255 ? 255 : value);

    // **A target of 0x40 and up names a slot parameter**, in exactly the
    // numbering the set commands use. Two disjoint ranges rather than a
    // renumbering or a mapping table: no byte in a MACR block that already
    // ships moves, and `fxpl_val`'s eight indices keep theirs.
    int slot = 0;
    int sparam = 0;
    bool slot_slide = false;
    const bool is_slot =
        mt.target < (uint8_t) kFxplSlotSlide &&
        fxpl_slot_decode((int) mt.target, &slot, &sparam, &slot_slide);

    if (is_slot && slot_is_global(slot)) {
      // **Once, whatever the scope.** A send and the master are one thing, not
      // one per channel, so a delta macro at scope 0xFF must not sum a reverb
      // size eight times -- which is the master-gain wart with an effect in it.
      const int row = slot_delta_row(slot, 0);
      if (deltas != nullptr) {
        deltas->slot[row][sparam] += slot_from_param((int) value);
        deltas->slot_touched[row] |= (uint8_t) (1u << sparam);
      } else {
        Slot *s = slot_at(mx, slot, 0);
        s->param[sparam] = slot_from_param((int) clamped);
      }
      continue;
    }

    int first;
    int last;
    if (mt.scope == kMacroScopeAll) {
      // **`m->channels`, not `kMaxChannels`.** A lane the module does not have
      // is a value nothing mixes -- and the next `fxpl_sync` would read the
      // stale write back out of it as though a row had asked for it.
      first = 0;
      last = m->channels;
    } else if (mt.scope == kMacroScopeSelf) {
      // ponytail: a meta lane belongs to no channel, so "the invoking channel"
      // names nothing and this is a no-op. It becomes reachable the day a
      // *channel* lane gains an invocation command; a meaning invented for it
      // here is a meaning that command would then be stuck with.
      continue;
    } else {
      // A scope naming a channel this module does not have is ignored at use,
      // the plane's rule for everything: a macro table must survive a song
      // being narrowed while somebody is still arranging it.
      if ((int) mt.scope >= m->channels)
        continue;
      first = (int) mt.scope;
      last = first + 1;
    }

    for (int c = first; c < last; ++c) {
      // An insert is per channel, so it walks `scope` like every other target
      // -- which is what makes scope 0xFF the way to reach every channel's
      // insert from a meta lane, and `kMacroScopeSelf` still nothing at all.
      if (is_slot) {
        const int row = slot_delta_row(slot, c);
        if (row < 0)
          continue;                 // an insert with no channel to name, ignored at use
        if (deltas != nullptr) {
          deltas->slot[row][sparam] += slot_from_param((int) value);
          deltas->slot_touched[row] |= (uint8_t) (1u << sparam);
        } else {
          slot_at(mx, slot, c)->param[sparam] = slot_from_param((int) clamped);
        }
        continue;
      }
      if (deltas != nullptr) {
        deltas->value[c][mt.target] += (float) value;
        deltas->touched[c] |= (uint16_t) (1u << mt.target);
        continue;
      }
      // Clamped on store, so exactly one int-to-float cast reaches `fxpl_val`.
      mx->fxpl_val[c][mt.target] = (float) clamped;
      if (mt.target == kFxplCutoff || mt.target == kFxplRes)
        mx->fxpl_filter[c] = true;
      else
        fxpl_write(mx, player, c, mt.target);
    }
  }
}

void
mixer_set_macro(Mixer *mx, int macro, int input) {
  if (macro < 1 || macro > kMaxMacros)
    return;
  const int i = macro - 1;
  // Clamped rather than masked: an input is a byte and a caller that computed
  // 300 meant "as far as it goes", not 44.
  mx->macro_in[i] = (uint8_t) (input < 0 ? 0 : (input > 255 ? 255 : input));
  mx->macro_pending |= (uint32_t) 1u << i;
}

void
fxpl_row(Mixer *mx, Player *player, int order, int row) {
  const Module *m = player->module;

  // **Clamped here on the same terms as `player_pattern`, and it has to be
  // here.** `mixer_render_add` takes `player->order` at the top of a block,
  // *before* the tick that would clamp it, so a caller that shrank the module
  // between one block and the next hands this a position the player has not
  // corrected yet. `player_start`'s contract says stop the transport first; a
  // module nobody mutated never reaches either branch.
  if (order < 0 || order >= m->order_count)
    order = 0;
  if (row < 0 || row >= m->rows)
    row = 0;
  const FxCell *cells =
      m->fx + ((size_t) player_pattern(m, order) * (size_t) m->rows +
               (size_t) row) * (size_t) module_lanes(m);

  // **Meta lanes first, then the channel columns left to right.** They are
  // stored the other way round; see the header for why the two orders differ.
  const int meta_at = m->channels * m->fx_columns;
  for (int t = 0; t < m->meta_columns; ++t) {
    const uint8_t macro = cells[meta_at + t].cmd;
    mx->fxpl_meta_cmd[t] = macro;
    mx->fxpl_meta_param[t] = cells[meta_at + t].param;

    // **A meta lane's byte is a macro index or a slot command, and the two
    // cannot collide**: a macro index is 1..32 and a slot command starts at
    // 0x40. This is the lane a send or the master is written from, because a
    // meta lane is the whole row and so writes a global thing exactly once.
    int slot = 0;
    int sparam = 0;
    bool slide = false;
    if (fxpl_slot_decode((int) macro, &slot, &sparam, &slide)) {
      // A slide belongs to the ticks after this one. An insert names no channel
      // from here, so it is ignored -- a macro with scope 0xFF is the way to
      // reach every channel's insert from a global place.
      if (!slide && slot_is_global(slot))
        slot_at(mx, slot, -1)->param[sparam] =
            slot_from_param((int) mx->fxpl_meta_param[t]);
      continue;
    }

    // One-based, so that 0 can mean "no invocation": `input` cannot be the
    // discriminator, 0 being a perfectly good input. A macro past the table is
    // ignored here rather than refused at load, like every other command in the
    // plane -- refusing would need a scan of the whole thing.
    if (macro == 0u || (int) macro > m->macro_count)
      continue;
    fxpl_macro(mx, player, &m->macros[macro - 1],
               (int) mx->fxpl_meta_param[t], nullptr);
  }

  for (int c = 0; c < m->channels; ++c) {
    for (int col = 0; col < m->fx_columns; ++col) {
      const FxCell &cell =
          cells[(size_t) c * (size_t) m->fx_columns + (size_t) col];
      const int cmd = (int) cell.cmd;
      uint8_t param = cell.param;

      // An empty cell stops whatever that column was sliding, which is what an
      // empty cell means in every tracker there is.
      mx->fxpl_cmd[c][col] = (uint8_t) cmd;
      if (cmd == 0)
        continue;

      // **The "parameter zero means the last one" memory is per (channel,
      // command), not per column, and the columns are read left to right** --
      // so a zero parameter in column 1 picks up what column 0 wrote for the
      // same command on this same row. At one column that was implicit; at four
      // it is a decision, and the other one (a memory per column) would make
      // the same two cells mean different things depending on which column an
      // editor happened to put them in.
      if (cmd < kFxplCmdCount) {
        if (param == 0)
          param = mx->fxpl_mem[c][cmd];
        else
          mx->fxpl_mem[c][cmd] = param;
      }
      mx->fxpl_param[c][col] = param;

      // A slide does nothing on tick 0 -- it runs on 1..speed-1, beside the
      // player's own. Everything else is a set and lands here; a set from a
      // later lane overwrites one from an earlier, which is what makes a
      // channel's own column able to trim a macro.
      if (fxpl_slide_index(cmd) >= 0)
        continue;

      switch (cmd) {
        case kFxplPanSet:
          mx->fxpl_val[c][kFxplPan] = (float) param;
          fxpl_write(mx, player, c, kFxplPan);
          break;
        case kFxplGainSet:
          mx->fxpl_val[c][kFxplGain] = (float) param;
          fxpl_write(mx, player, c, kFxplGain);
          break;
        case kFxplCutoffSet:
          mx->fxpl_val[c][kFxplCutoff] = (float) param;
          mx->fxpl_filter[c] = true;
          break;
        case kFxplResSet:
          mx->fxpl_val[c][kFxplRes] = (float) param;
          mx->fxpl_filter[c] = true;
          break;
        case kFxplTypeSet:
          // Masked rather than refused: four types, and a parameter is clamped.
          mx->fxpl_type[c] = (uint8_t) (param & 3);
          mx->fxpl_filter[c] = true;
          break;
        default: {
          if (cmd >= kFxplSendSet && cmd < kFxplSendSet + kSends) {
            const int index = kFxplSend + (cmd - kFxplSendSet);
            mx->fxpl_val[c][index] = (float) param;
            fxpl_write(mx, player, c, index);
            break;
          }
          // **A channel lane reaches its own insert and nothing else.** A send
          // or the master written from four channel lanes is the master-gain
          // wart with an effect in it: four columns each sliding one reverb
          // size would sum four deltas into one value. It is a slot-id range
          // check, so it costs the format none of its opacity about what the
          // parameter behind that id means.
          int slot = 0;
          int sparam = 0;
          bool slide = false;
          if (fxpl_slot_decode(cmd, &slot, &sparam, &slide) && !slide &&
              slot == kSlotInsert)
            mx->insert[c].param[sparam] = slot_from_param((int) param);
          // Anything else is a command this reader does not know. Ignored.
          break;
        }
      }
    }
  }

  // **External input, after the row's own cells.** A macro invoked from outside
  // the pattern is the host's parameter, and a host that could be overruled by
  // the tune it is driving is not a parameter -- so the game's value lands last
  // and wins for this row.
  //
  // One integer read when nothing is pending, which is the bit-identity
  // guarantee: a mixer nobody has called `mixer_set_macro` on runs exactly the
  // program it ran before this existed.
  if (mx->macro_pending != 0u) {
    const uint32_t pending = mx->macro_pending;
    mx->macro_pending = 0u;
    // **In index order, and a plain scan of 32 bits.** A count-trailing-zeros
    // intrinsic is a compiler builtin with no portable spelling, and this file
    // may not reach for one: the render match across targets is a measured
    // property, so nothing in the path gets to depend on the toolchain.
    for (int i = 0; i < kMaxMacros; ++i) {
      if ((pending & ((uint32_t) 1u << i)) == 0u)
        continue;
      // Past the module's table is ignored here rather than refused at the
      // setter, exactly as a meta lane's index is: the setter has no module to
      // ask, and two answers about what an unknown macro means is one too many.
      if (i >= m->macro_count)
        continue;
      // **A delta macro is not reachable from outside, and the skip is written
      // rather than left to `fxpl_macro`'s early return.** A delta macro is a
      // per-tick step re-fired from the meta latch for the length of a row;
      // external input has no latch, so one step would be an arbitrary fraction
      // of a slide nobody asked for. A host parameter is a value -- invoke an
      // absolute macro with it.
      if ((m->macros[i].flags & kMacroDelta) != 0u)
        continue;
      fxpl_macro(mx, player, &m->macros[i], (int) mx->macro_in[i], nullptr);
    }
  }
}

void
fxpl_slide(Mixer *mx, Player *player) {
  const Module *m = player->module;

  FxplDeltas d;
  for (int c = 0; c < m->channels; ++c) {
    d.touched[c] = 0u;
    for (int i = 0; i < kFxplValues; ++i)
      d.value[c][i] = 0.f;
  }
  for (int rowi = 0; rowi < kSlotDeltaRows; ++rowi) {
    d.slot_touched[rowi] = 0u;
    for (int i = 0; i < 8; ++i)
      d.slot[rowi][i] = 0.f;
  }

  // Meta first here too, though for a delta nothing turns on it: a sum is a sum
  // whichever order it is taken in, and matching `fxpl_row` costs nothing.
  for (int t = 0; t < m->meta_columns; ++t) {
    const int macro = (int) mx->fxpl_meta_cmd[t];

    int slot = 0;
    int sparam = 0;
    bool slide = false;
    if (fxpl_slot_decode(macro, &slot, &sparam, &slide)) {
      if (slide && slot_is_global(slot)) {
        const int rowi = slot_delta_row(slot, -1);
        d.slot[rowi][sparam] +=
            slot_from_param((int) (int8_t) mx->fxpl_meta_param[t]);
        d.slot_touched[rowi] |= (uint8_t) (1u << sparam);
      }
      continue;
    }

    if (macro == 0 || macro > m->macro_count)
      continue;
    fxpl_macro(mx, player, &m->macros[macro - 1],
               (int) mx->fxpl_meta_param[t], &d);
  }

  for (int c = 0; c < m->channels; ++c) {
    for (int col = 0; col < m->fx_columns; ++col) {
      int slot = 0;
      int sparam = 0;
      bool slide = false;
      if (fxpl_slot_decode((int) mx->fxpl_cmd[c][col], &slot, &sparam,
                           &slide)) {
        if (slide && slot == kSlotInsert) {
          const int rowi = slot_delta_row(slot, c);
          d.slot[rowi][sparam] +=
              slot_from_param((int) (int8_t) mx->fxpl_param[c][col]);
          d.slot_touched[rowi] |= (uint8_t) (1u << sparam);
        }
        continue;
      }
      const int index = fxpl_slide_index((int) mx->fxpl_cmd[c][col]);
      if (index < 0)
        continue;
      // **Signed, so one command slides both ways.** Eight bits of parameter is
      // what the plane exists to offer -- the nibble pair every ProTracker slide
      // uses is four, and steps audibly across a long sweep -- and the direction
      // has to come out of the same byte.
      const float step = (float) (int) (int8_t) mx->fxpl_param[c][col];
      d.value[c][index] += step;
      d.touched[c] |= (uint16_t) (1u << index);
    }
  }

  // And stored once per value, so a macro and a plain slide on one target sum
  // rather than the second overwriting the first.
  for (int c = 0; c < m->channels; ++c) {
    if (d.touched[c] == 0u)
      continue;
    for (int i = 0; i < kFxplValues; ++i) {
      if ((d.touched[c] & (uint16_t) (1u << i)) == 0u)
        continue;
      // Player pan is the audible value, including instruments, note commands
      // and live strip edits. Cache only the result, never an independent base.
      const float base = i == kFxplPan ? fxpl_clamp(128.f + player->pan[c] * 127.f)
                                      : mx->fxpl_val[c][i];
      mx->fxpl_val[c][i] = fxpl_clamp(base + d.value[c][i]);
      if (i == kFxplCutoff || i == kFxplRes)
        mx->fxpl_filter[c] = true;
      else
        fxpl_write(mx, player, c, i);
    }
  }

  // The slots' half of the same store. **`Slot::param` is the accumulator** --
  // it persists across ticks exactly as `fxpl_val` does, which is why widening
  // the macro target range needed no second one.
  for (int rowi = 0; rowi < kSlotDeltaRows; ++rowi) {
    if (d.slot_touched[rowi] == 0u)
      continue;
    int channel;
    const int slot = slot_delta_row_slot(rowi, &channel);
    Slot *s = slot_at(mx, slot, channel);
    for (int i = 0; i < 8; ++i) {
      if ((d.slot_touched[rowi] & (uint8_t) (1u << i)) == 0u)
        continue;
      s->param[i] = slot_clamp(s->param[i] + d.slot[rowi][i]);
    }
  }
}

// Consume the player's event after lifecycle sync and before row dispatch.
// No player writes here: note/instrument/pan commands have already run.
static void
mixer_reset_tracks(Mixer *mx, const Player *player) {
  if (mx->reset_seen == player->reset_serial) return;
  mx->reset_seen = player->reset_serial;
  for (int c = 0; c < player->module->channels; ++c) {
    if (!(player->reset_mask & (1u << c))) continue;
    for (int i = 0; i < kFxplCmdCount; ++i) mx->fxpl_mem[c][i] = 0;
    for (int col = 0; col < kMaxFxColumns; ++col)
      mx->fxpl_cmd[c][col] = mx->fxpl_param[c][col] = 0;
    mx->fxpl_val[c][kFxplPan] = fxpl_clamp(128.f + player->reset_pan[c] * 127.f);
    mx->fxpl_val[c][kFxplGain] = fxpl_clamp(mx->master_gain * 128.f);
    mx->fxpl_val[c][kFxplCutoff] = 255.f;
    mx->fxpl_val[c][kFxplRes] = 0.f;
    mx->fxpl_filter[c] = false;
    mx->fxpl_type[c] = 0;
    for (int s = 0; s < kSends; ++s) {
      mx->send_level[c][s] = config_send_level(player->module->mix, c, s);
      mx->fxpl_val[c][kFxplSend + s] = fxpl_clamp(mx->send_level[c][s] * 255.f);
    }
    slot_revert(&mx->insert[c]);
  }
}

void
fxpl_run(Mixer *mx, Player *player, int order, int row, int tick) {
  if (!player->module->fx) {
    mixer_reset_tracks(mx, player);
    return;
  }
  const uint64_t n = player->ticks_elapsed;
  uint64_t ticks;
  if (!mx->fxpl_synced || mx->fxpl_epoch != player->pan_epoch || n < mx->fxpl_seen) {
    // Backwards means the player restarted or seeked; an unsynced mixer against
    // an already-running player is the same problem. Drop every slide in flight
    // rather than replaying the gap -- those accumulators belong to a row
    // nobody is on any more.
    fxpl_sync(mx, player);
    ticks = 1;
  } else {
    ticks = n - mx->fxpl_seen;
    if (ticks == 0) {
      mixer_reset_tracks(mx, player);
      return;
    }
  }
  mixer_reset_tracks(mx, player);
  mx->fxpl_epoch = player->pan_epoch;
  mx->fxpl_seen = n;

  for (uint64_t k = 0; k < ticks; ++k) {
    if (k == 0 && tick == 0)
      fxpl_row(mx, player, order, row);
    else
      fxpl_slide(mx, player);
  }
  // ponytail: `ticks` is 1 at every tempo and sample rate a tune is played at
  // -- it passes 1 only once a whole tick fits inside one output frame -- and
  // the ones after the first are taken as slide ticks on the latched row. Carry
  // a per-tick row identity here when something really renders at 400 Hz.
}

void
soft_clip_process(float *l, float *r, int frames) {
  // Per sample and stateless: a sample under the knee is returned as it came,
  // bit for bit. The clamp is the last ulp of `clip_curve`'s own bound, not a
  // clip in front of it.
  for (int i = 0; i < frames; ++i) {
    const float al = std::fabs(l[i]), ar = std::fabs(r[i]);
    if (al > kClipKnee) l[i] = clip_ceil(l[i] < 0.f ? -clip_curve(al) : clip_curve(al));
    if (ar > kClipKnee) r[i] = clip_ceil(r[i] < 0.f ? -clip_curve(ar) : clip_curve(ar));
  }
}

void
mixer_render_add(Mixer *mx, Player *player, double *buffer, int frames,
                 int channels, float sample_rate, const float *host_gain) {
  if (mx == nullptr || !player_playback_allowed(player) ||
      !player->playing)
    return;
  if (buffer == nullptr || frames <= 0 || channels <= 0)
    return;

  const double rate = sample_rate > 0.f ? (double) sample_rate : 48000.0;
  const float frate = (float) rate;
  const Module *m = player->module;

  const bool stereo = channels >= 2;
  float gain_l[kMaxChannels];
  float gain_r[kMaxChannels];
  mixer_pan_gains(player, stereo, gain_l, gain_r);

  // **Null means the plane machinery does not run at all**, rather than running
  // with commands that happen to be no-ops. That is the difference between the
  // mixer being bit for bit `render_add` for a v1 file and being merely very
  // close to it.
  const bool plane = m->fx != nullptr;

  // A Send with no effect returns nothing, so it is not run at all; a Bus with no effect is a
  // group and passes what is routed into it, so it always runs.
  bool send_on[kSends];
  for (int s = 0; s < kSends; ++s)
    send_on[s] = send_runs(mx->send[s].kind, mx->send_mode[s]);

  int frame = 0;
  while (frame < frames) {
    // Apply strip state before sequencing so commands on the landing row win.
    const bool restart = mx->strip_seen != player->pan_epoch;
    for (int c = 0; c < kMaxChannels; ++c) {
      const bool edited = (mx->strip_pan_dirty & (1u << c)) != 0;
      if (!restart && !edited) continue;
      if (mx->channel_pan[c])
        player_set_pan(player, c, pan_from_byte(mx->channel_pan[c]));
      else if (edited) {
        player->pan_held[c] = false;
        player_instrument_pan(player, c, player->channels[c].instrument);
      }
    }
    mx->strip_seen = player->pan_epoch;
    mx->strip_pan_dirty = 0;
    // Where the sequencer stands *before* the tick, which is the only place the
    // plane can learn which row is starting. See fxpl_run.
    const int at_order = player->order;
    const int at_row = player->row;
    const int at_tick = player_row_pending(player) ? 0 : 1;

    int run = player_run_begin(player, rate, frames - frame);
    if (run == 0)
      return;
    // `player_run_begin` promises kMaxBlock, and the scratch above is sized on
    // that promise. Clamping is what makes it a bound rather than a comment --
    // an assertion here compiles to nothing in the build that ships.
    if (run > kMaxBlock)
      run = kMaxBlock;
    // How long this chunk is, for the meters' release. A run is a real slice of
    // time and not a fixed one -- `player_run_begin` cuts it at the next tick --
    // so a fall per BLOCK would be a fall that changed with the tempo.
    const float run_secs = frate > 0.f ? (float) run / frate : 0.f;

    // The beat a synced delay divides, per run because an Fxx can move it
    // mid-block. A row lasts `speed` ticks of 2.5/bpm seconds.
    const float beat = player->bpm > 0
                           ? (float) (m->rows_per_beat * player->speed) * 2.5f /
                                 (float) player->bpm
                           : 0.f;
    for (int s = 0; s < kSends; ++s)
      mx->send[s].beat_seconds = beat;
    for (int m = 0; m < kMixrMasterSlots; ++m)
      mx->master_fx[m].beat_seconds = beat;

    // **A module with no plane drops what was queued rather than holding it.** The
    // plane is where a macro is applied, so a pending input has nowhere to go --
    // and held, it would fire on the first row of the next module that DOES have
    // one, at an index that means something else there. Guarded on the mask, so a
    // mixer nobody has queued anything on is not written to at all.
    if (!plane && mx->macro_pending != 0u)
      mx->macro_pending = 0u;

    mixer_pan_gains(player, stereo, gain_l, gain_r);

    if (plane || mx->reset_seen != player->reset_serial) {
      fxpl_run(mx, player, at_order, at_row, at_tick);
      // Pan is the one thing the plane writes that was hoisted out of the loop,
      // so it is the one thing that has to be taken again.
      mixer_pan_gains(player, stereo, gain_l, gain_r);
    }

    for (int i = 0; i < run; ++i) {
      mx->mix_l[i] = 0.f;
      mx->mix_r[i] = 0.f;
    }
    for (int s = 0; s < kSends; ++s) {
      if (!send_on[s])
        continue;
      for (int i = 0; i < run; ++i) {
        mx->send_bus[s][0][i] = 0.f;
        mx->send_bus[s][1][i] = 0.f;
      }
    }

    for (int c = 0; c < m->channels; ++c) {
      float *sum=mx->voice[c];
      float sum_r[kMaxBlock], scratch[kMaxBlock], scratch_r[kMaxBlock];
      bool st=false, have=false;
      for (int nc=0;nc<m->note_columns[c];++nc) {
        Channel *ch=player_voice(player,c,nc);
        if (ch->instrument<=0) continue;
        const int vi=nc ? kMaxChannels+(c*3+nc-1) : c;
        float *v=scratch;
      const Instrument &ins = m->instruments[ch->instrument - 1];

      // **A new note gets a clean filter**, or a resonant one rings the
      // previous note's tail into the attack of the next. `Channel` carries no
      // trigger flag to read, so there are two tells and a voice needs whichever
      // of them moves for it:
      //
      // - `pos`, for anything that walks a sample. A run never crosses a tick,
      //   so nothing but a trigger (or a 9xx offset, which is one) can move it
      //   between runs, and a loop wrap happens inside the run and never shows
      //   up here.
      // - `synth_age`, for a synth. **A drum voice never touches `pos` at all**,
      //   so the first tell cannot fire for one — harmless only while no synth
      //   instrument carries a filter flag, and a bug the day one does.
      //
      // `synth_age` cannot miss a retrigger: `synth_trigger` is the only thing
      // that zeroes it and `channel_sample` is the only thing that changes it
      // otherwise, one step per rendered sample. So a trigger's zero can equal
      // the stored value only if the voice has rendered nothing since its last
      // trigger — and a voice triggered inside `player_run_begin` above is
      // playing by construction and renders the whole of the run that triggered
      // it, so the stored value is at least one.
      if (ch->pos != mx->voice_pos[vi] || ch->synth_age != mx->voice_age[vi]) {
        fx::svf_reset(&mx->voice_filter[vi]);
        fx::svf_reset(&mx->voice_filter_r[vi]);
      }

      // **A stereo sample runs the strip in stereo, decided per run**: a channel's instrument
      // changes only on a trigger, and a run never crosses a tick. `vr` IS `v` for a mono voice,
      // so everything below reads the right side through it and a mono voice does exactly the
      // arithmetic it always did.
      const bool voice_st = (ins.flags & kInstrumentStereo) != 0u;
      float *vr = voice_st ? scratch_r : v;
      if (voice_st) {
        for (int i = 0; i < run; ++i)
          channel_sample2(ch, ins, &v[i], &vr[i]);
      } else {
        for (int i = 0; i < run; ++i)
          v[i] = channel_sample(ch, ins);
      }
      mx->voice_pos[vi] = ch->pos;
      mx->voice_age[vi] = ch->synth_age;

      // **Before the insert, and before the mute.** The instrument's filter is
      // part of the voice -- the insert is the user's effect on top of the
      // sound the module asks for -- and it runs for a muted channel for the
      // same reason channel_sample does: a filter that stopped being advanced
      // would hand back the state from before the mute when the channel comes
      // out of it.
      //
      // Coefficients once per run, never per sample: `svf_set` costs a tan()
      // and a run is at most kMaxBlock frames, which is what that cap is for.
      //
      // **The plane takes this filter over rather than adding a second one.**
      // A channel is one voice with one SVF; a plane cutoff on a channel whose
      // instrument carries no filter flag switches this on, and one on a
      // channel whose instrument does replaces what the instrument asked for.
      // Two in series would be a filter the format never described.
      const bool plane_filter = plane && mx->fxpl_filter[c];
      if (plane_filter || (ins.flags & kInstrumentFilter) != 0u) {
        fx::Svf *f = &mx->voice_filter[vi];
        int type;
        if (plane_filter) {
          fx::svf_set(f, fxpl_to_cutoff(mx->fxpl_val[c][kFxplCutoff]),
                      fxpl_to_unit(mx->fxpl_val[c][kFxplRes]), frate);
          type = (int) mx->fxpl_type[c];
        } else {
          fx::svf_set(f, (float) ins.filter_cutoff_hz,
                      (float) ins.filter_res * (1.f / 255.f), frate);
          type = (int) ((ins.flags & kInstrumentFilterType) >> 2);
        }
        for (int i = 0; i < run; ++i)
          v[i] = voice_filter_sample(f, type, v[i]);
        if (voice_st) {
          fx::Svf *fr = &mx->voice_filter_r[vi];
          fr->a1 = f->a1;                // the same coefficients, the right side's own state
          fr->a2 = f->a2;
          fr->a3 = f->a3;
          fr->k = f->k;
          for (int i = 0; i < run; ++i)
            vr[i] = voice_filter_sample(fr, type, vr[i]);
        }
      }

        if (!have) for (int i=0;i<run;++i) { sum[i]=v[i]; sum_r[i]=vr[i]; }
        else for (int i=0;i<run;++i) { sum[i]+=v[i]; sum_r[i]+=vr[i]; }
        have=true; st=st || voice_st;
      }
      if (!have) continue;
      float *v=sum, *vr=st ? sum_r : sum;

      // Sampled even when muted, because channel_sample is what advances the
      // position and a channel that stopped being read would freeze and then
      // jump back in when it unmuted. Everything downstream is skipped, sends
      // included: a mute you can still hear through the reverb is not a mute.
      // `channel_silent` rather than a second reading of `muted`: the tune's
      // own per-section mute has to reach this loop as well, and it did not the
      // day it was added to the other one.
      if (channel_silent(m, player, c))
        continue;

      if (st)
        slot_process_stereo(&mx->insert[c], v, vr, run, frate);
      else
        slot_process_mono(&mx->insert[c], v, run, frate);

      // **The fader, after the insert and before everything that leaves the strip** -- the send
      // taps and the pan both -- so a track pulled down takes its reverb with it. Branched at
      // unity, which is every channel of the default block: `x * 1.f` is exact, but a branch
      // is also no work.
      const float vol = mx->channel_volume[c];
      if (vol != 1.f) {
        for (int i = 0; i < run; ++i)
          v[i] *= vol;
        if (st)
          for (int i = 0; i < run; ++i)
            vr[i] *= vol;
      }
      // Frame-major kMaxChannels stride. One host factor before both dry and sends;
      // null leaves the ordinary arithmetic unchanged. Voices/inserts already advanced.
      if (host_gain) {
        for (int i = 0; i < run; ++i) {
          const float g = host_gain[(frame + i) * kMaxChannels + c];
          v[i] *= g;
          if (st) vr[i] *= g;
        }
      }
      // A mono caller gets a stereo voice's mid, as `render_add` gives it.
      if (st && !stereo)
        for (int i = 0; i < run; ++i)
          v[i] = vr[i] = (v[i] + vr[i]) * 0.5f;

      // **The taps are stereo and after the pan**, so a channel panned left reaches the reverb
      // on the left. At centre both gains are exactly 1.f and `x * 1.f` is exact, so a centred
      // tune's taps are bit for bit the mono taps they replaced. A Bus takes no taps: it takes
      // whole channels (NTRK-42), and mixing the two into one buffer would be two kinds of input
      // with one fader.
      for (int s = 0; s < kSends; ++s) {
        if (!send_on[s] || mx->send_mode[s] == SendMode::kBus)
          continue;
        const float level = mx->send_level[c][s];
        if (level == 0.f)
          continue;
        float *bus_l = mx->send_bus[s][0];
        float *bus_r = mx->send_bus[s][1];
        const float gl = gain_l[c], gr = gain_r[c];
        for (int i = 0; i < run; ++i) {
          bus_l[i] += v[i] * gl * level;
          bus_r[i] += vr[i] * gr * level;
        }
      }

      // **Where the channel goes**: the master, or a Bus it is routed into -- instead of the
      // master, not as well, which is what makes the Bus's return the group's fader. An output
      // naming a send that is not a Bus is ignored at use (the setter refuses it too), so a send
      // switched back to Send mode does not swallow the channels that were grouped into it.
      float *out_l = mx->mix_l, *out_r = mx->mix_r;
      const int to = (int) mx->channel_output[c];
      if (to > 0 && to <= kSends && mx->send_mode[to - 1] == SendMode::kBus) {
        out_l = mx->send_bus[to - 1][0];
        out_r = mx->send_bus[to - 1][1];
      }
      for (int i = 0; i < run; ++i) {
        out_l[i] += v[i] * gain_l[c];
        out_r[i] += vr[i] * gain_r[c];
      }
    }

    // The sends run whether or not anything fed them this block. A reverb whose
    // source has stopped is a reverb in the middle of its tail, and a bus that
    // is only processed while signal is arriving cuts every tail off at the
    // last note.
    for (int s = 0; s < kSends; ++s) {
      if (!send_on[s])
        continue;
      float *bus_l = mx->send_bus[s][0];
      float *bus_r = mx->send_bus[s][1];

      slot_process_stereo(&mx->send[s], bus_l, bus_r, run, frate);

      // A Send with no effect in it returns nothing -- the `send_on` skip above is the whole
      // behaviour. It is an effect send, not a second copy of the dry mix, and returning the
      // dry would just double every voice feeding it. A Bus with no effect reaches here and
      // `slot_process_stereo` leaves it untouched: the group passes through.
      //
      // **The return level scales what comes back**, and the unity case is branched rather
      // than multiplied by 1: `1.f * x` is not the identity for every x this can carry --
      // it turns a negative zero positive -- and the fully-returned path is what every
      // blessed fingerprint rests on, bit for bit.
      // What this send is putting out, AFTER its effect and before the return:
      // the question is whether the bus has signal, and a return of zero is a
      // choice about the mix rather than a silent send.
      peak_hold(&mx->slot_peak[s], run_peak(bus_l, bus_r, run), run_secs);

      // **Where the return goes**: the master, or a HIGHER send -- processed later in this same
      // loop, so its bus has everything by the time it runs. A destination that is not running
      // (a Send with no effect) would drop the signal on the floor, so it goes to the master.
      float *ret_l = mx->mix_l, *ret_r = mx->mix_r;
      const int to = (int) mx->send_output[s];
      if (to > s + 1 && to <= kSends && send_on[to - 1]) {
        ret_l = mx->send_bus[to - 1][0];
        ret_r = mx->send_bus[to - 1][1];
      }
      const float ret = mx->return_level[s];
      if (ret >= 1.f) {
        for (int i = 0; i < run; ++i) {
          ret_l[i] += bus_l[i];
          ret_r[i] += bus_r[i];
        }
      } else if (ret > 0.f) {
        for (int i = 0; i < run; ++i) {
          ret_l[i] += bus_l[i] * ret;
          ret_r[i] += bus_r[i] * ret;
        }
      }
      // ...and at zero nothing is added at all, so a silenced send costs the mix nothing
      // while its tail still runs -- which is what keeps turning one down and back up from
      // restarting the reverb.
    }

    // Gain before the master effect, because a saturator's character is a
    // function of the level going into it -- staging it after would make the
    // master fader a distortion control.
    const float k = mx->master_gain * kHeadroom;
    for (int i = 0; i < run; ++i) {
      mx->mix_l[i] *= k;
      mx->mix_r[i] *= k;
    }

    for (int m = 0; m < kMixrMasterSlots; ++m)
      slot_process_stereo(&mx->master_fx[m], mx->mix_l, mx->mix_r, run, frate);

    // Mid/side. Skipped at exactly 1 and for a mono caller: `(l+r)*0.5 +
    // (l-r)*0.5` is `l` in arithmetic and not always in floats, so computing it
    // would cost the bit-identity that "width is off" is supposed to mean.
    if (stereo && mx->width != 1.f) {
      const float w = mx->width;
      for (int i = 0; i < run; ++i) {
        const float mid = (mx->mix_l[i] + mx->mix_r[i]) * 0.5f;
        const float side = (mx->mix_l[i] - mx->mix_r[i]) * 0.5f * w;
        mx->mix_l[i] = mid + side;
        mx->mix_r[i] = mid - side;
      }
    }

    soft_clip_process(mx->mix_l, mx->mix_r, run);

    // The master is what the caller is about to hear -- after the gain, the
    // master effect, the width and the soft clipper. **And every send that did NOT
    // run this block falls too**: a slot switched off mid-tail would otherwise
    // hold its last peak forever, which reads as a bus still running.
    peak_hold(&mx->slot_peak[kSends], run_peak(mx->mix_l, mx->mix_r, run), run_secs);
    for (int s = 0; s < kSends; ++s)
      if (!send_on[s])
        peak_hold(&mx->slot_peak[s], 0.f, run_secs);

    for (int i = 0; i < run; ++i) {
      const int at = frame + i;
      for (int c = 0; c < channels; ++c)
        buffer[at * channels + c] +=
            (double) ((c & 1) ? mx->mix_r[i] : mx->mix_l[i]);
    }

    player_run_end(player, run);
    frame += run;
  }
}

// ----------------------------------------------------------------------------
// -- Describing a cell
// ----------------------------------------------------------------------------
//
// See ntrk_mix.h for the split and the buffer contract. Nothing below allocates
// or reads anything the caller did not hand in, so an editor may call it on
// every keystroke.

const char *
fx_kind_name(FxKind kind) {
  switch (kind) {
    case FxKind::kNone:   return "None";
    case FxKind::kShape:  return "Shaper";
    case FxKind::kFilter: return "Filter";
    case FxKind::kDelay:  return "Delay";
    case FxKind::kReverb: return "Reverb";
    case FxKind::kLimiter: return "Limiter";
    default:        return nullptr;
  }
}

const char *
fx_param_name(FxKind kind, int param) {
  if (param < 0 || param >= 8)
    return nullptr;
  // The layout `Slot`'s own comment tabulates, and this is the only other place
  // it is written. **The trailing nulls are not a gap**: those indices are spare
  // on purpose, so an effect can grow a knob without moving the meaning of one
  // a caller already stores, and "param 6" is the right thing to say about one.
  static const char *const shape[8]  = {"Kind", "Drive", "Dry"};
  static const char *const filter[8] = {"Mode", "Cutoff", "Resonance"};
  static const char *const delay[8]  = {"Time", "Feedback", "Damping", "Mix",
                                        "Ping-pong", "Sync"};
  static const char *const limiter[8] = {"Threshold", "Ceiling", "Release"};
  // Index 1 keeps the bare name it has always printed. It is the treble shelf
  // and index 6 is the bass one, but renaming it would move a string an editor
  // and this library's own tests already read, for no new information.
  static const char *const reverb[8] = {"Size", "Damping", "Predelay", "Width",
                                        "Mix", "Decay", "Damping LF",
                                        "Diffusion"};
  switch (kind) {
    case FxKind::kShape:  return shape[param];
    case FxKind::kFilter: return filter[param];
    case FxKind::kDelay:  return delay[param];
    case FxKind::kReverb: return reverb[param];
    case FxKind::kLimiter: return limiter[param];
    default:        return nullptr;
  }
}

int
fx_param_choice_count(FxKind kind, int param) {
  // **The counts `slot_apply` itself passes to `slot_choice`**, which is what makes this a
  // reading of the decode rather than a second opinion about it. A parameter with no choices
  // is continuous and answers 0.
  if (kind == FxKind::kShape && param == 0)
    return 4;                            // slot_choice(param[0], 4) -> fx::ShapeKind
  if (kind == FxKind::kFilter && param == 0)
    return 3;                            // slot_choice(param[0], 3) -> FilterMode
  if (kind == FxKind::kDelay && param == 4)
    return 2;                            // param[4] > 0.5f -> ping-pong on/off
  if (kind == FxKind::kDelay && param == 5)
    return kDelaySyncCount;              // slot_delay_seconds
  return 0;
}

const char *
fx_param_choice_name(FxKind kind, int param, int i) {
  const int n = fx_param_choice_count(kind, param);
  if (i < 0 || i >= n)
    return nullptr;
  static const char *const shapes[4] = {"warm", "crunch", "tape", "fold"};
  static const char *const offOn[2]  = {"off", "on"};
  if (kind == FxKind::kShape)
    return shapes[i];
  // The filter's own list, which `instrument_param_table` already reads — an editor's copy
  // would have been the third place these four words were written.
  if (kind == FxKind::kFilter)
    return filter_mode_names(nullptr)[i];
  if (kind == FxKind::kDelay && param == 5)
    return kDelaySyncNames[i];
  return offOn[i];
}

// One decimal, signed where negative -- text_fixed2's sibling for dB.
static void
text_fixed1(TextOut *t, double v) {
  long tenths = (long) std::lround(v * 10.0);
  if (tenths < 0) {
    text_char(t, '-');
    tenths = -tenths;
  }
  text_int(t, tenths / 10);
  text_char(t, '.');
  text_char(t, (char) ('0' + (int) (tenths % 10)));
}

size_t
fx_param_value_text(FxKind kind, int param, float v, char *out, size_t cap) {
  TextOut t;
  text_init(&t, out, cap);
  const int n = fx_param_choice_count(kind, param);
  if (n > 0) {
    const char *name = fx_param_choice_name(kind, param, slot_choice(v, n));
    text_add(&t, name != nullptr ? name : "");
    return t.len;
  }
  if (kind == FxKind::kFilter && param == 1) {
    if (v <= 0.f) {
      text_add(&t, "off");               // `slot_filter_on`: a cutoff of zero is off
      return t.len;
    }
    const float hz = fxpl_to_cutoff(v * 255.f);
    if (hz >= 1000.f) {
      text_fixed1(&t, hz / 1000.0);
      text_add(&t, " kHz");
    } else {
      text_int(&t, (long) std::lround(hz));
      text_add(&t, " Hz");
    }
    return t.len;
  }
  if ((kind == FxKind::kDelay && param == 0) || (kind == FxKind::kReverb && param == 2)) {
    const float seconds = kind == FxKind::kDelay ? kSlotDelayMaxSeconds : kSlotPredelayMaxSeconds;
    text_int(&t, (long) std::lround(double(v) * seconds * 1000.0));
    text_add(&t, " ms");
    return t.len;
  }
  if (kind == FxKind::kLimiter && param <= 1) {
    const double db = -(param == 0 ? kSlotLimiterRangeDb : kSlotCeilingRangeDb) * v;
    text_fixed1(&t, std::fabs(db) < 0.05 ? 0.0 : db);
    text_add(&t, " dB");
    return t.len;
  }
  if (kind == FxKind::kLimiter && param == 2) {
    text_int(&t, (long) std::lround(double(slot_limiter_release(v)) * 1000.0));
    text_add(&t, " ms");
    return t.len;
  }
  if (kind == FxKind::kReverb && param >= 5 && v <= 0.f) {
    text_add(&t, "auto");                // derived from the size, `reverb_derived`
    return t.len;
  }
  text_int(&t, (long) std::lround(double(v) * 100.0));
  text_char(&t, '%');
  return t.len;
}

size_t
level_text(float gain, char *out, size_t cap) {
  TextOut t;
  text_init(&t, out, cap);
  if (!(gain > 0.f)) {
    text_add(&t, "-inf dB");
    return t.len;
  }
  const double db = 20.0 * std::log10((double) gain);
  if (db > 0.05)
    text_char(&t, '+');
  text_fixed1(&t, std::fabs(db) < 0.05 ? 0.0 : db);
  text_add(&t, " dB");
  return t.len;
}

float
fx_param_default(FxKind kind, int param, bool wet) {
  if (param < 0 || param >= kMixrSlotParams)
    return 0.f;
  // **Beside `fx_param_name`, and in the same shape**, because they answer two halves of one
  // question: what a knob is called and where it starts. A table in an editor would be the
  // second answer, and the one that goes stale when an effect grows a knob here.
  //
  // A slot switched on with every knob at zero is an effect that does nothing -- a reverb of
  // size 0 and mix 0 -- so the tune sounds identical and the panel says "Reverb". These are
  // the numbers that make "switch it on" mean "hear it".
  static const float shape[kMixrSlotParams]  = {0.f, 0.3f, 0.f};
  static const float filter[kMixrSlotParams] = {0.f, 0.7f, 0.2f};
  // Sync at 1/8D: the delay a tracker tune usually wants, and it follows the tempo.
  static const float delay[kMixrSlotParams]  = {0.3f, 0.35f, 0.3f, 1.f, 0.f,
                                                slot_choice_param(7, kDelaySyncCount)};
  // -3 dB threshold into a -1.2 dB ceiling, 200 ms release: a master that
  // catches peaks without pumping, with the ceiling under the soft clipper's
  // knee so nothing after it reshapes what it let through.
  static const float limiter[kMixrSlotParams] = {0.125f, 0.1f, 0.44f};
  static const float reverb[kMixrSlotParams] = {0.5f, 0.4f, 0.1f, 1.f,
                                                1.f,  0.5f, 0.3f, 0.7f};
  const float *t;
  switch (kind) {
    case FxKind::kShape:  t = shape;  break;
    case FxKind::kFilter: t = filter; break;
    case FxKind::kDelay:  t = delay;  break;
    case FxKind::kReverb: t = reverb; break;
    case FxKind::kLimiter: t = limiter; break;
    default: return 0.f;
  }
  float v = t[param];
  // **A send is fully wet and an insert is not**, which is the one default that depends on
  // where the slot sits rather than on what is in it: a send carries only the effect and the
  // dry path is the channel itself, while a master slot at full wet replaces the whole mix.
  if (!wet && fx_param_name(kind, param) != nullptr) {
    const char *n = fx_param_name(kind, param);
    if (n[0] == 'M' && n[1] == 'i' && n[2] == 'x' && n[3] == '\0')
      v = 0.25f;
  }
  return v;
}

void
config_seed_slot(uint8_t *block, int slot) {
  if (!config_readable(block) || slot < 0 || slot >= kMixrFxSlots)
    return;
  const FxKind kind = config_slot_kind(block, slot);
  // **Wet only on a send in Send mode**: its output is the effect alone and the dry path is the
  // channel itself. A Bus carries the channels routed into it, so it is an insert on the group;
  // a master slot is an insert on the mix.
  const bool wet = slot < kSends && config_send_mode(block, slot) == SendMode::kSend;
  for (int p = 0; p < kMixrSlotParams; ++p)
    config_set_slot_param(block, slot, p, fx_param_default(kind, p, wet));
}

void
config_seed_insert(uint8_t *block, int channel) {
  if (!config_readable(block) || channel < 0 || channel >= kMaxChannels)
    return;
  const FxKind kind = config_channel_insert_kind(block, channel);
  for (int p = 0; p < kMixrSlotParams; ++p)
    config_set_channel_insert_param(block, channel, p, fx_param_default(kind, p, false));
}

// The send names below are spelled out rather than counted, so this is the
// place that notices if the bus count ever moves.
static_assert(kSends == 4, "the slot and value names below name four sends");

const char *
fxpl_slot_name(int slot) {
  // "Master FX" for id 4 as it always was -- a describe string files and editors already read.
  static const char *const names[kSlotCount] = {
      "Send 1", "Send 2", "Send 3", "Send 4", "Master FX", "Insert",
      "Master FX 2", "Master FX 3"};
  if (slot < 0 || slot >= kSlotCount)
    return nullptr;
  return names[slot];
}

const char *
fxpl_value_name(int index) {
  static const char *const names[kFxplValues] = {
      "Pan",          "Master gain",  "Cutoff",       "Resonance",
      "Send 1 level", "Send 2 level", "Send 3 level", "Send 4 level"};
  if (index < 0 || index >= kFxplValues)
    return nullptr;
  return names[index];
}

// "Send 2 (Reverb) Damping", or "Send 2 param 1" where the kind is not to hand.
// **The degraded form is not a placeholder** — it is exactly what the format
// itself knows, and an editor showing it is telling the truth about a file
// whose meaning depends on a slot the caller has not configured.
//
// `channel` is only read by `kSlotInsert`, and a negative one leaves the kind
// unresolved rather than guessing at channel zero.
// `slot_at` wants a mutable mixer and both callers here only read, so the slot
// is reached directly. Same three cases, and the same range check.
//
// **A null mixer and an unresolvable slot are one answer**, because they mean
// the same thing to everything above: the kind is not to hand, so the format's
// own index form is what there is to say.
static const Slot *
slot_const_at(const Mixer *mx, int slot, int channel) {
  if (mx == nullptr)
    return nullptr;
  if (slot >= kSlotSend && slot < kSlotSend + kSends)
    return &mx->send[slot];
  const int m = slot_master_index(slot);
  if (m >= 0)
    return &mx->master_fx[m];
  if (slot == kSlotInsert && channel >= 0 && channel < kMaxChannels)
    return &mx->insert[channel];
  return nullptr;
}

// Where a slot's kind is read from. **A live mixer when the caller has one, else the module's
// saved `MIXR` block** -- the same kinds, since the mixer is built from the block, and an editor
// holds the module and never the audio thread's mixer. Both null is the index form.
struct KindSource {
  const Mixer *mx;
  const Module *m;
};

static bool
slot_kind_in(const KindSource &src, int slot, int channel, FxKind *kind) {
  if (const Slot *s = slot_const_at(src.mx, slot, channel)) {
    *kind = s->kind;
    return true;
  }
  // A block the reader would refuse names no kind: `kNone` from it would read as "an empty
  // slot", which is a claim about a tune that has no mixer config at all.
  if (src.m == nullptr || !config_readable(src.m->mix))
    return false;
  if (slot >= kSlotSend && slot < kSlotSend + kSends) {
    *kind = config_slot_kind(src.m->mix, slot);
    return true;
  }
  const int mi = slot_master_index(slot);
  if (mi >= 0) {
    *kind = config_slot_kind(src.m->mix, kSends + mi);
    return true;
  }
  if (slot == kSlotInsert && channel >= 0 && channel < kMaxChannels) {
    *kind = config_channel_insert_kind(src.m->mix, channel);
    return true;
  }
  return false;
}

static void
slot_param_text(TextOut *t, const KindSource &src, int slot, int param, int channel) {
  const char *sn = fxpl_slot_name(slot);
  if (sn != nullptr) {
    text_add(t, sn);
  } else {
    text_add(t, "Slot ");
    text_int(t, (long) slot);
  }

  FxKind kind = FxKind::kNone;
  const bool known = slot_kind_in(src, slot, channel, &kind);

  const char *pn = nullptr;
  if (known) {
    const char *kn = fx_kind_name(kind);
    text_add(t, " (");
    text_add(t, kn != nullptr ? kn : "unknown kind");
    text_add(t, ")");
    pn = fx_param_name(kind, param);
  }

  if (pn != nullptr) {
    text_char(t, ' ');
    text_add(t, pn);
  } else {
    text_add(t, " param ");
    text_int(t, (long) param);
  }
}

// " (Reverb)" after a send's number when its kind is to hand, nothing when it is not.
// **A level command names the effect it feeds**, because "Set send 2 level" is a sentence the
// person has to look up, and the kind loaded in the slot is the answer. Unlike `slot_param_text`
// the unresolved form stays the bare number: that is what the format knows, said once.
static void
text_send_kind(TextOut *t, const KindSource &src, int send) {
  FxKind kind = FxKind::kNone;
  if (!slot_kind_in(src, kSlotSend + send, -1, &kind))
    return;
  const char *kn = fx_kind_name(kind);
  text_add(t, " (");
  text_add(t, kn != nullptr ? kn : "unknown kind");
  text_add(t, ")");
}

// "Set send 2 (Reverb) level" / "Send 2 (Reverb) slide": **the one wording**, for the status
// line and the completion list both.
static void
send_command_text(TextOut *t, const KindSource &src, int cmd) {
  const bool slide = cmd >= kFxplSendSlide;
  const int send = cmd - (slide ? kFxplSendSlide : kFxplSendSet);
  text_add(t, slide ? "Send " : "Set send ");
  text_int(t, (long) (send + 1));
  text_send_kind(t, src, send);
  text_add(t, slide ? " slide" : " level");
}

// The mixer range's "parameter zero means the last one" memory, said rather
// than printed as a zero: a zero pan is hard left and a zero step holds a value
// still, so an editor showing 0.00 for a cell that repeats the previous one is
// showing a number the player never uses.
static void
text_mixer_value(TextOut *t, uint8_t param, bool slide) {
  if (param == 0) {
    text_add(t, slide ? " (last step)" : " -> (last parameter)");
    return;
  }
  if (slide) {
    text_char(t, ' ');
    text_step(t, param);
    text_add(t, "/tick");
  } else {
    text_add(t, " -> ");
    text_unit(t, param);
  }
}

size_t
macro_describe(const Mixer *mx, const Module *m, int macro, int input,
               char *out, size_t cap) {
  TextOut t;
  text_init(&t, out, cap);

  if (macro <= 0) {
    text_add(&t, "None");
    return t.len;
  }

  text_add(&t, "Macro ");
  text_int(&t, (long) macro);

  // A cell naming a macro past the table is ignored where it is used rather
  // than refused at load, so this is a cell an editor really does see.
  if (m == nullptr || macro > m->macro_count || macro > kMaxMacros) {
    text_add(&t, " (not in the table), input ");
    text_int(&t, (long) input);
    return t.len;
  }

  const Macro &mac = m->macros[macro - 1];
  const bool delta = (mac.flags & kMacroDelta) != 0u;
  text_add(&t, delta ? " (delta), input " : " (absolute), input ");
  text_int(&t, (long) input);

  // Legal, and what an editor holds while somebody is still filling one in.
  if (mac.target_count == 0) {
    text_add(&t, ": no targets");
    return t.len;
  }

  for (int k = 0; k < (int) mac.target_count && k < kMaxMacroTargets; ++k) {
    const MacroTarget &mt = mac.targets[k];
    text_add(&t, k == 0 ? ": " : ", ");

    int slot = 0;
    int param = 0;
    bool slide = false;
    const bool is_slot =
        mt.target < (uint8_t) kFxplSlotSlide &&
        fxpl_slot_decode((int) mt.target, &slot, &param, &slide);

    if (is_slot) {
      // Only a scope naming one channel can resolve an insert's kind; "all" and
      // "self" reach several slots or none, so the index form is the honest
      // answer for both.
      slot_param_text(&t, KindSource{mx, m}, slot, param,
                      mt.scope < (uint8_t) kMaxChannels ? (int) mt.scope : -1);
    } else {
      const char *vn = fxpl_value_name((int) mt.target);
      if (mt.target >= kFxplSend && mt.target < kFxplSend + kSends) {
        // The kind goes after the number, as a send level command's does.
        text_add(&t, "Send ");
        text_int(&t, (long) (mt.target - kFxplSend + 1));
        text_send_kind(&t, KindSource{mx, m}, mt.target - kFxplSend);
        text_add(&t, " level");
      } else if (vn != nullptr) {
        text_add(&t, vn);
      } else {
        text_add(&t, "target 0x");
        text_hex(&t, mt.target, 2);
      }
    }

    text_add(&t, " [");
    if (is_slot && slot_is_global(slot))
      text_add(&t, "global");        // written once, whatever the scope says
    else if (mt.scope == kMacroScopeAll)
      text_add(&t, "all");
    else if (mt.scope == kMacroScopeSelf)
      text_add(&t, "self");
    else {
      text_add(&t, "ch");
      text_int(&t, (long) mt.scope);
    }
    text_add(&t, "]");

    // **The value this input lands on, not the scale and offset raw.**
    // `(scale * input + offset) / 256` is not arithmetic to do in one's head at
    // a status bar, and the input is right there in the cell.
    const long v = ((long) mt.scale * (long) input + (long) mt.offset) / 256;
    if (delta) {
      // A delta is gathered unclamped and clamped once at the store, so the
      // step shown here is the step, not what a clamp might leave of it.
      text_char(&t, ' ');
      text_signed2(&t, v, 255);
      text_add(&t, "/tick");
    } else {
      text_add(&t, " -> ");
      text_fixed2(&t, v < 0 ? 0 : (v > 255 ? 255 : v), 255);
    }
  }
  return t.len;
}

// `Sxy` for a set and `Dxy` for a slide, x the slot and y the parameter. Not a
// table: there are 128 of them and the two digits are the decode.
static void
slot_cmd_mnemonic(uint8_t cmd, char out[4]) {
  // 0x40..0x7F set, 0x80..0xBF slide, both `slot << 3 | param`.
  const uint8_t rel = (uint8_t) ((cmd - 0x40u) & 0x3Fu);
  out[0] = cmd < 0x80u ? 'S' : 'D';
  out[1] = (char) ('0' + (rel >> 3));
  out[2] = (char) ('0' + (rel & 7u));
  out[3] = '\0';
}

// **Every plane command with a fixed meaning, in one table** — the mixer range,
// and the two the player owns. `fxpl_mnemonic` reads it and so does
// `command_at`, which is the whole point: the mnemonic an editor draws in the
// grid and the name it offers in a completion list cannot name two different
// commands if they are the same row.
//
// The slot range is not here and cannot be: its name depends on the kind loaded
// in the slot, which is runtime state. `command_slot_fill` builds those.
static const CmdInfo *
plane_fixed_table(int *count) {
  // One list, in `ntrk.h`. These four names were written out twice in this file
  // before, and an editor's instrument panel would have been the third copy.
  const char *const *kFilterTypes = filter_mode_names(nullptr);
  static const CmdInfo kTable[20] = {
      {0x01, "PAN", "Set pan", ParamShape::Continuous, 0, nullptr},
      {0x02, "PNS", "Pan slide", ParamShape::Continuous, 0, nullptr},
      {0x03, "VOL", "Set master gain", ParamShape::Continuous, 0, nullptr},
      {0x04, "VLS", "Master gain slide", ParamShape::Continuous, 0, nullptr},
      {0x05, "CTF", "Set cutoff", ParamShape::Continuous, 0, nullptr},
      {0x06, "CTS", "Cutoff slide", ParamShape::Continuous, 0, nullptr},
      {0x07, "RES", "Set resonance", ParamShape::Continuous, 0, nullptr},
      {0x08, "RSS", "Resonance slide", ParamShape::Continuous, 0, nullptr},
      {0x09, "FLT", "Set filter type", ParamShape::Choice, 4, kFilterTypes},
      {0x10, "SN1", "Set send 1 level", ParamShape::Continuous, 0, nullptr},
      {0x11, "SN2", "Set send 2 level", ParamShape::Continuous, 0, nullptr},
      {0x12, "SN3", "Set send 3 level", ParamShape::Continuous, 0, nullptr},
      {0x13, "SN4", "Set send 4 level", ParamShape::Continuous, 0, nullptr},
      {0x14, "SS1", "Send 1 slide", ParamShape::Continuous, 0, nullptr},
      {0x15, "SS2", "Send 2 slide", ParamShape::Continuous, 0, nullptr},
      {0x16, "SS3", "Send 3 slide", ParamShape::Continuous, 0, nullptr},
      {0x17, "SS4", "Send 4 slide", ParamShape::Continuous, 0, nullptr},
      {0x30, "ACC", "Accent", ParamShape::Continuous, 0, nullptr},
      {0x31, "SLD", "Slide", ParamShape::Continuous, 0, nullptr},
      {kFxplResetTrack, "RST", "Reset Track State", ParamShape::Choice, 2, reset_scope_names()},
  };
  if (count != nullptr)
    *count = 20;
  return kTable;
}

void
fxpl_mnemonic(FxCell cell, char out[4]) {
  const uint8_t c = cell.cmd;
  const char *m = "???";
  char buf[4];
  if (c == 0u) {
    m = "...";
  } else if (c >= (uint8_t) kFxplSlotSet && c < (uint8_t) kFxplSlotEnd) {
    slot_cmd_mnemonic(c, buf);
    m = buf;
  } else {
    int n = 0;
    const CmdInfo *tab = plane_fixed_table(&n);
    for (int i = 0; i < n; ++i) {
      if (tab[i].cmd == c) {
        m = tab[i].mnemonic;
        break;
      }
    }
  }
  out[0] = m[0];
  out[1] = m[1];
  out[2] = m[2];
  out[3] = '\0';
}

size_t
fxpl_describe(const Mixer *mx, const Module *m, int channel, FxCell cell,
              char *out, size_t cap) {
  TextOut t;
  text_init(&t, out, cap);
  const bool meta = channel < 0;
  const int cmd = (int) cell.cmd;

  if (cmd == 0) {
    text_add(&t, "None");
    return t.len;
  }

  // **A meta lane's first byte is a macro index below 0x40 and a slot command
  // above it, and the two cannot collide** — a macro index is 1..32. So the
  // lane decides, and only for the low range.
  if (meta && cmd < kFxplSlotSet)
    return macro_describe(mx, m, cmd, (int) cell.param, out, cap);

  int slot = 0;
  int param = 0;
  bool slide = false;
  if (fxpl_slot_decode(cmd, &slot, &param, &slide)) {
    slot_param_text(&t, KindSource{mx, m}, slot, param, channel);
    if (slide) {
      text_char(&t, ' ');
      text_step(&t, cell.param);
      text_add(&t, "/tick");
    } else {
      text_add(&t, " -> ");
      text_unit(&t, cell.param);
    }
    // **Which lane may carry which slot is a slot-id range check**, so saying
    // it here costs the format none of its opacity — and it is the thing an
    // editor most needs said, because a send written into a channel lane looks
    // exactly like a command that works.
    // Every id 0..7 names a slot now (master FX 2/3 took the last spares), so the only
    // mistakes left to say are the lane ones.
    if (meta && !slot_is_global(slot))
      text_add(&t, " (an insert names no channel here, ignored)");
    else if (!meta && slot_is_global(slot))
      text_add(&t, " (a global slot is meta-lane only, ignored)");
    return t.len;
  }

  if (cmd >= kFxplSendSet && cmd < kFxplSendSet + kSends) {
    send_command_text(&t, KindSource{mx, m}, cmd);
    text_mixer_value(&t, cell.param, false);
    return t.len;
  }
  if (cmd >= kFxplSendSlide && cmd < kFxplSendSlide + kSends) {
    send_command_text(&t, KindSource{mx, m}, cmd);
    text_mixer_value(&t, cell.param, true);
    return t.len;
  }
  if (cmd == kFxplTypeSet) {
    const char *const *types = filter_mode_names(nullptr);
    text_add(&t, "Set filter type");
    if (cell.param == 0) {
      text_add(&t, " -> (last parameter)");
    } else {
      // Masked rather than refused, exactly as `fxpl_row` masks it.
      text_add(&t, " -> ");
      text_add(&t, types[cell.param & 3u]);
    }
    return t.len;
  }

  const char *name = nullptr;
  bool is_slide = false;
  switch (cmd) {
    case kFxplPanSet:      name = "Set pan"; break;
    case kFxplPanSlide:    name = "Pan slide"; is_slide = true; break;
    case kFxplGainSet:     name = "Set master gain"; break;
    case kFxplGainSlide:   name = "Master gain slide"; is_slide = true; break;
    case kFxplCutoffSet:   name = "Set cutoff"; break;
    case kFxplCutoffSlide: name = "Cutoff slide"; is_slide = true; break;
    case kFxplResSet:      name = "Set resonance"; break;
    case kFxplResSlide:    name = "Resonance slide"; is_slide = true; break;
    default: break;
  }
  if (name != nullptr) {
    text_add(&t, name);
    text_mixer_value(&t, cell.param, is_slide);
    return t.len;
  }

  // **Delegated rather than repeated.** The player owns 0x30..0x3F, and a
  // second copy of that table here is the drift this file exists to prevent.
  if (cmd >= (int) kFxplAccent && cmd < 0x40) {
    const size_t n = fxpl_player_describe(cell.cmd, cell.param, out, cap);
    if (n != 0)
      return n;
    text_init(&t, out, cap);
  }

  text_add(&t, "Unknown command 0x");
  text_hex(&t, (unsigned) cmd, 2);
  return t.len;
}

// ----------------------------------------------------------------------------
// -- Enumerating commands
// ----------------------------------------------------------------------------

// A meta lane carries eight parameters for every global slot, set and slide: the sends, then
// master FX 1..3. **Not a contiguous id range** -- id 5 is the insert between master FX 1 and 2
// -- so the ids are listed in the order they are offered, and each is checked against
// `slot_is_global` below, which stays the one answer to "is this a global slot".
static const int kMetaSlotIds[kMixrFxSlots] = {kSlotSend + 0, kSlotSend + 1, kSlotSend + 2,
                                               kSlotSend + 3, kSlotMaster,   kSlotMaster2,
                                               kSlotMaster3};
static const int kMetaSetCount = kMixrFxSlots * 8;

static bool
command_from_row(Lane lane, const CmdInfo &row, const KindSource &src, CommandInfo *out) {
  out->lane = lane;
  out->cmd = row.cmd;
  for (int i = 0; i < 3; ++i)
    out->mnemonic[i] = row.mnemonic[i];
  out->mnemonic[3] = '\0';
  TextOut t;
  text_init(&t, out->name, sizeof out->name);
  if (lane != Lane::NoteEffect && row.cmd >= kFxplSendSet && row.cmd < kFxplSendSlide + kSends)
    send_command_text(&t, src, row.cmd);     // names the effect the send holds
  else
    text_add(&t, row.name);
  out->shape = row.shape;
  out->choice_count = row.choice_count;
  out->choice = row.choice;
  return true;
}

// A slot set or slide, resolved against whatever kind the mixer has loaded.
// **The name is `slot_param_text`'s, called rather than copied**, so the
// completion list and the status bar say the same words about the same cell.
static bool
command_slot_fill(Lane lane, uint8_t cmd, const KindSource &src, CommandInfo *out,
                  int channel) {
  static const char *const kShapeKinds[4] = {"warm", "crunch", "tape", "fold"};
  static const char *const kFilterModes[3] = {"lowpass", "highpass",
                                              "bandpass"};
  static const char *const kOnOff[2] = {"off", "on"};

  int slot = 0;
  int param = 0;
  bool slide = false;
  if (!fxpl_slot_decode((int) cmd, &slot, &param, &slide))
    return false;
  // Which slots a lane may name, which is `fxpl_row`'s own range check: a
  // channel lane reaches its own insert and a meta lane the global slots.
  if (lane == Lane::PlaneChannel ? slot != kSlotInsert : !slot_is_global(slot))
    return false;

  out->lane = lane;
  out->cmd = cmd;
  slot_cmd_mnemonic(cmd, out->mnemonic);
  TextOut t;
  text_init(&t, out->name, sizeof out->name);
  slot_param_text(&t, src, slot, param, channel);
  out->shape = ParamShape::Continuous;
  out->choice_count = 0;
  out->choice = nullptr;

  FxKind kind = FxKind::kNone;
  if (!slot_kind_in(src, slot, channel, &kind))
    return true;      // no kind to hand: a byte is all the format itself knows
  if (fx_param_name(kind, param) == nullptr) {
    // A spare index of a known kind, or a slot switched off. Nothing reads the
    // byte, and `Unused` says so rather than offering a range that does nothing.
    out->shape = ParamShape::Unused;
    return true;
  }
  // **A slide stays continuous even where the parameter it moves is a choice.**
  // That is the point of a discrete parameter being a band of the same 0..1: a
  // slide sweeps a shaper through its four kinds, and a dropdown of four is the
  // wrong thing to offer for the step that does it.
  if (slide)
    return true;
  if (kind == FxKind::kShape && param == 0) {
    out->shape = ParamShape::Choice;
    out->choice_count = 4;
    out->choice = kShapeKinds;
  } else if (kind == FxKind::kFilter && param == 0) {
    out->shape = ParamShape::Choice;
    out->choice_count = 3;
    out->choice = kFilterModes;
  } else if (kind == FxKind::kDelay && param == 4) {
    out->shape = ParamShape::Choice;
    out->choice_count = 2;
    out->choice = kOnOff;
  }
  return true;
}

int
command_count(Lane lane) {
  int n = 0;
  switch (lane) {
    case Lane::NoteEffect:
      note_fx_table(&n);
      return n;
    case Lane::PlaneChannel:
      plane_fixed_table(&n);
      return n + 16;              // this channel's insert, eight set and eight slide
    case Lane::PlaneMeta:
      return kMetaSetCount * 2;
  }
  return 0;
}

static bool
command_at_src(Lane lane, int index, const KindSource &src, CommandInfo *out, int channel) {
  if (out == nullptr || index < 0 || index >= command_count(lane))
    return false;

  if (lane == Lane::NoteEffect)
    return command_from_row(lane, note_fx_table(nullptr)[index], src, out);

  if (lane == Lane::PlaneChannel) {
    int n = 0;
    const CmdInfo *tab = plane_fixed_table(&n);
    if (index < n)
      return command_from_row(lane, tab[index], src, out);
    const int k = index - n;                 // 0..7 the sets, 8..15 the slides
    const int base = k < 8 ? kFxplSlotSet : kFxplSlotSlide - 8;
    return command_slot_fill(lane, (uint8_t) (base + kSlotInsert * 8 + k), src, out, channel);
  }

  // Meta: every global slot's eight sets in slot order, then its eight slides.
  const bool slide = index >= kMetaSetCount;
  const int k = slide ? index - kMetaSetCount : index;
  const int id = kMetaSlotIds[k / 8];
  if (!slot_is_global(id))
    return false;
  return command_slot_fill(lane,
                           (uint8_t) ((slide ? kFxplSlotSlide : kFxplSlotSet) + id * 8 + k % 8),
                           src, out, channel);
}

static bool
command_lookup_src(Lane lane, uint8_t cmd, const KindSource &src, CommandInfo *out,
                   int channel) {
  if (out == nullptr)
    return false;
  if (lane != Lane::NoteEffect && cmd >= (uint8_t) kFxplSlotSet &&
      cmd < (uint8_t) kFxplSlotEnd)
    return command_slot_fill(lane, cmd, src, out, channel);
  // **A meta lane's bytes below 0x40 are macro indices, not commands.** A
  // macro's name and targets belong to the module, so there is no row to find
  // and `macro_describe` is what reads one.
  if (lane == Lane::PlaneMeta)
    return false;

  int n = 0;
  const CmdInfo *tab =
      lane == Lane::NoteEffect ? note_fx_table(&n) : plane_fixed_table(&n);
  for (int i = 0; i < n; ++i) {
    if (tab[i].cmd == cmd)
      return command_from_row(lane, tab[i], src, out);
  }
  return false;
}

bool
command_at(Lane lane, int index, const Mixer *mx, CommandInfo *out, int channel) {
  return command_at_src(lane, index, KindSource{mx, nullptr}, out, channel);
}

bool
command_at_in(Lane lane, int index, const Module *m, CommandInfo *out, int channel) {
  return command_at_src(lane, index, KindSource{nullptr, m}, out, channel);
}

bool
command_lookup(Lane lane, uint8_t cmd, const Mixer *mx, CommandInfo *out, int channel) {
  return command_lookup_src(lane, cmd, KindSource{mx, nullptr}, out, channel);
}

bool
command_lookup_in(Lane lane, uint8_t cmd, const Module *m, CommandInfo *out, int channel) {
  return command_lookup_src(lane, cmd, KindSource{nullptr, m}, out, channel);
}

size_t
command_choice_text(const CommandInfo *ci, int choice, char *out, size_t cap) {
  TextOut t;
  text_init(&t, out, cap);
  if (ci == nullptr || ci->choice == nullptr || choice < 0 ||
      choice >= ci->choice_count)
    return t.len;
  text_add(&t, ci->choice[choice]);
  return t.len;
}

// Which alternative a parameter byte selects. Three different readings, and
// each one is the reading the code that acts on the byte already does.
static int
command_choice_index(const CommandInfo *ci, uint8_t param) {
  if (ci->choice_count <= 0)
    return 0;
  if ((ci->lane == Lane::NoteEffect && ci->cmd == kFxResetTrack) ||
      (ci->lane == Lane::PlaneChannel && ci->cmd == kFxplResetTrack)) {
    const ResetScope scope = reset_scope(param);
    return scope == ResetScope::Track ? 0 : scope == ResetScope::All ? 1 : -1;
  }
  if (ci->lane == Lane::NoteEffect) {
    // Every choice in that lane is an `E` sub-command, so the value is the low
    // nibble. Glissando is on for anything but zero; a waveform selector is
    // three bits, two of shape and one for the retrigger.
    const int v = (int) (param & 15u);
    if (ci->cmd == 0xE3u)
      return v != 0 ? 1 : 0;
    return v % ci->choice_count;
  }
  if (ci->cmd == (uint8_t) kFxplTypeSet)
    return (int) (param & 3u);        // masked exactly as `fxpl_row` masks it
  return slot_choice(slot_from_param((int) param), ci->choice_count);
}

static void
note_value_text(TextOut *t, const CommandInfo *ci, uint8_t param) {
  const long hi = (long) ((param >> 4) & 15u);
  const long lo = (long) (param & 15u);

  if (ci->shape == ParamShape::SplitNibble) {
    switch (ci->cmd) {
      case 0x00:
        if (param == 0u) {
          text_add(t, "none");
          return;
        }
        text_char(t, '+');
        text_int(t, hi);
        text_add(t, " +");
        text_int(t, lo);
        return;
      case 0x04:
      case 0x07:
        if (param == 0u) {
          text_add(t, "(unchanged)");
          return;
        }
        text_add(t, "speed ");
        text_int(t, hi);
        text_add(t, ", depth ");
        text_int(t, lo);
        return;
      case 0x0E: {
        // **The container renders through the sub-command it selects.** Two
        // nibbles would be a number a reader has to split again, and the split
        // is exactly what the table already knows how to do.
        CommandInfo sub;
        if (!command_lookup(Lane::NoteEffect,
                            (uint8_t) (0xE0u | (unsigned) hi), nullptr, &sub))
          return;
        char b[48];
        command_value_text(&sub, param, b, sizeof b);
        text_add(t, sub.mnemonic);
        if (b[0] != '\0') {
          text_char(t, ' ');
          text_add(t, b);
        }
        return;
      }
      default:
        // 0x05, 0x06 and 0x0A: a volume slide, up winning over down exactly as
        // `volume_slide` resolves it.
        if (param == 0u) {
          text_add(t, "(unchanged)");
          return;
        }
        text_char(t, hi > 0 ? '+' : '-');
        text_int(t, hi > 0 ? hi : lo);
        text_add(t, "/tick");
        return;
    }
  }

  switch (ci->cmd) {
    case 0x01:
    case 0x02:
    case 0x03:
      if (param == 0u) {
        text_add(t, "(unchanged)");
        return;
      }
      text_add(t, "speed ");
      text_int(t, (long) param);
      return;
    case 0x08: text_pan(t, (long) param); return;
    case 0x09:
      if (param == 0u) {
        text_add(t, "(unchanged)");
        return;
      }
      text_int(t, (long) param * 256);
      text_add(t, " frames");
      return;
    case 0x0B:
      text_add(t, "order ");
      text_int(t, (long) param);
      return;
    case 0x0C: text_int(t, param > 64u ? 64 : (long) param); return;
    case 0x0D:
      // Decimal, which is ProTracker's: 0x10 is row ten, not row sixteen.
      text_add(t, "row ");
      text_int(t, hi * 10 + lo);
      return;
    case 0x0F:
      if (param == 0u) {
        text_add(t, "(ignored)");
        return;
      }
      text_int(t, (long) param);
      text_add(t, param < 32u ? " ticks/row" : " BPM");
      return;
    case 0xE6:
      if (lo == 0) {
        text_add(t, "set loop point");
        return;
      }
      text_int(t, lo);
      text_add(t, " times");
      return;
    case 0xE8: text_pan(t, lo * 17); return;
    case 0xE9:
      text_int(t, lo);
      text_add(t, " ticks");
      return;
    case 0xEC:
      text_add(t, "tick ");
      text_int(t, lo);
      return;
    case 0xED:
      text_int(t, lo);
      text_add(t, " ticks");
      return;
    case 0xEE:
      text_int(t, lo);
      text_add(t, " rows");
      return;
    default:
      // The rest is a plain number: a fine slide, a finetune, a retrigger.
      text_int(t, ci->cmd >= 0xE0u ? lo : (long) param);
      return;
  }
}

static void
plane_value_text(TextOut *t, const CommandInfo *ci, uint8_t param) {
  const uint8_t c = ci->cmd;

  // **A slot command carries no "parameter zero means the last one" memory**, so
  // it is the one range that prints its zero: zero is a legitimate normalised
  // value and a zero step a legitimate way to hold one still.
  if (c >= (uint8_t) kFxplSlotSet && c < (uint8_t) kFxplSlotEnd) {
    if (c >= (uint8_t) kFxplSlotSlide) {
      text_step(t, param);
      text_add(t, "/tick");
    } else {
      text_unit(t, param);
    }
    return;
  }

  const bool slide = fxpl_slide_index((int) c) >= 0;
  if (c < (uint8_t) kFxplCmdCount && param == 0u) {
    text_add(t, slide ? "(last step)" : "(last parameter)");
    return;
  }
  if (slide) {
    text_step(t, param);
    text_add(t, "/tick");
    return;
  }
  if (c == (uint8_t) kFxplPanSet) {
    text_pan(t, (long) param);
    return;
  }
  if (c == kFxplSlide) {              // 0x31, the player's glide time in ticks
    if (param == 0u) {
      text_add(t, "off");
      return;
    }
    text_int(t, (long) param);
    text_add(t, " ticks");
    return;
  }
  // A gain, a cutoff, a resonance, a send level, an accent: all 0..1 in the
  // command's own parameter space, which is where a slide accumulates.
  text_unit(t, param);
}

size_t
command_value_text(const CommandInfo *ci, uint8_t param, char *out,
                   size_t cap) {
  TextOut t;
  text_init(&t, out, cap);
  if (ci == nullptr || ci->shape == ParamShape::Unused)
    return t.len;      // nothing reads the byte; a number here would be a lie
  if (ci->shape == ParamShape::Choice) {
    const int index = command_choice_index(ci, param);
    if (index < 0) {
      text_add(&t, "Invalid operand, ignored");
      return t.len;
    }
    return command_choice_text(ci, index, out, cap);
  }
  if (ci->lane == Lane::NoteEffect)
    note_value_text(&t, ci, param);
  else
    plane_value_text(&t, ci, param);
  return t.len;
}

}  // namespace mix
}  // namespace ntrk
