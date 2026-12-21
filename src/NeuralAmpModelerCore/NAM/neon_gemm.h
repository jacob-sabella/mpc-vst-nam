#pragma once
// NEON kernels for the WaveNet hot path on 32-bit and 64-bit ARM (mpc-vst-nam patch, see src/VENDORED.md).
//
//   out(O x F) = post( init + sum over taps t of W_t(O x I_t) * in_t(I_t x F) )
//
//   init: 0, bias, out itself, or src + bias (a residual connection)
//   post: nothing, fast_tanh or leaky ReLU; and optionally head += the result
//
// Everything is column-major, as Eigen stores it: column f of in_t starts at in_t + f * ldi_t and holds I_t channels,
// column i of W_t starts at W_t + i * O and holds O output channels; out, src and head are dense (column stride O).
//
// The vector lanes run over output channels (4 per register). The micro-kernel is 8 output channels by 4 frames:
// 8 accumulators that stay in registers for the whole sum over taps and input channels, with each weight load feeding
// four frames. A dilated convolution's taps and the layer's input mixin are all taps of one pass, and the activation
// and the head sum are applied to the accumulators before the single store, so a WaveNet layer writes its z once
// instead of making separate passes for the mixin, the sum, the activation and the head. Only O = 8 and O = 16 are
// handled (A1 standard and lite, A2 Full); small_layer below covers whole layers of 2 to 4 channels (A2 Lite).
// Callers keep their own code for anything else.
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
  #include <arm_neon.h>
  #define NAM_HAVE_NEON_GEMM 1

namespace nam
{
namespace neon
{

enum class Init
{
  Zero,
  Bias,
  Accumulate, // out += ...
  SrcBias // out = src + bias + ...
};

enum class Act
{
  None,
  Tanh, // fast_tanh
  Leaky // leaky ReLU with 0 <= slope <= 1
};

struct Tap
{
  const float* in; // column 0 of the input block
  int ldi; // input column stride (floats)
  int I; // input channels
  const float* w; // O x I weights, column-major
};

struct Args
{
  int O = 0, F = 0;
  int ntaps = 0;
  Tap taps[10];
  Init init = Init::Zero;
  const float* bias = nullptr;
  const float* src = nullptr; // Init::SrcBias
  Act act = Act::None;
  float slope = 0.0f; // Act::Leaky
  float* head = nullptr; // when set: head += result
  float* out = nullptr;
};

inline bool supports(const int O)
{
  return O == 8 || O == 16;
}

namespace detail
{

// fast_tanh (activations.h) on four values, in 13 vector operations:
//  - |x + e*x*|x|| is written |x| + e*x^2 (the same value: x and 1 + e*|x| never have opposite signs);
//  - the division is a reciprocal estimate and one Newton step, within 1e-5 of dividing, against fast_tanh's own
//    3e-3 from tanh.
static inline float32x4_t tanh4(const float32x4_t x)
{
  const float32x4_t a = vdupq_n_f32(2.45550750702956f), b = vdupq_n_f32(0.893229853513558f),
                    c = vdupq_n_f32(0.821226666969744f), d = vdupq_n_f32(2.44506634652299f),
                    e = vdupq_n_f32(0.814642734961073f);
  const float32x4_t ax = vabsq_f32(x);
  const float32x4_t x2 = vmulq_f32(x, x);
  const float32x4_t num = vmulq_f32(x, vmlaq_f32(vmlaq_f32(a, a, ax), vmlaq_f32(b, c, ax), x2));
  const float32x4_t den = vmlaq_f32(d, vaddq_f32(d, x2), vmlaq_f32(ax, e, x2));
  float32x4_t r = vrecpeq_f32(den);
  r = vmulq_f32(r, vrecpsq_f32(den, r));
  return vmulq_f32(num, r);
}

template <Init INIT>
static inline float32x4_t init_vec(const Args& a, const int row, const int f)
{
  switch (INIT)
  {
    case Init::Bias: return vld1q_f32(a.bias + row);
    case Init::Accumulate: return vld1q_f32(a.out + f * a.O + row);
    case Init::SrcBias: return vaddq_f32(vld1q_f32(a.src + f * a.O + row), vld1q_f32(a.bias + row));
    default: return vdupq_n_f32(0.0f);
  }
}

template <Act ACT, bool HEAD>
static inline void finish(const Args& a, float32x4_t v, const int row, const int f)
{
  if (ACT == Act::Tanh)
    v = tanh4(v);
  else if (ACT == Act::Leaky) // x > 0 ? x : slope * x, which for 0 <= slope <= 1 is max(x, slope * x)
    v = vmaxq_f32(v, vmulq_n_f32(v, a.slope));
  vst1q_f32(a.out + f * a.O + row, v);
  if (HEAD)
  {
    float* h = a.head + f * a.O + row;
    vst1q_f32(h, vaddq_f32(vld1q_f32(h), v));
  }
}

// 8 rows (r0 .. r0+7) x 4 frames (f .. f+3).
template <Init INIT, Act ACT, bool HEAD>
static inline void tile8x4(const Args& a, const int r0, const int f)
{
  const int O = a.O;
  float32x4_t a0l = init_vec<INIT>(a, r0, f), a0h = init_vec<INIT>(a, r0 + 4, f);
  float32x4_t a1l = init_vec<INIT>(a, r0, f + 1), a1h = init_vec<INIT>(a, r0 + 4, f + 1);
  float32x4_t a2l = init_vec<INIT>(a, r0, f + 2), a2h = init_vec<INIT>(a, r0 + 4, f + 2);
  float32x4_t a3l = init_vec<INIT>(a, r0, f + 3), a3h = init_vec<INIT>(a, r0 + 4, f + 3);
  for (int t = 0; t < a.ntaps; t++)
  {
    const Tap& tp = a.taps[t];
    const int I = tp.I, ldi = tp.ldi;
    const float* wp = tp.w + r0;
    const float* i0 = tp.in + (long)f * ldi;
    const float* i1 = i0 + ldi;
    const float* i2 = i1 + ldi;
    const float* i3 = i2 + ldi;
    int i = 0;
  #if !defined(__aarch64__)
    // armv7: the whole run of 4-channel steps in one assembly loop with a fixed register plan, so nothing spills and
    // every load lands well before its first use: inputs in q0-q3 (by-scalar operands must be in d0-d15), weights
    // double-buffered in q4-q7, the 8 accumulators in what is left (q8-q15). The low halves of the inputs (channels
    // i, i+1) are free for the last 16 multiply-adds of a step, so the next step's are loaded there; the last step is
    // a copy without those loads, so nothing past the input is read. In C, compilers fuse vmlaq_lane_f32 into VFMA
    // (armv7 has no VFMA by scalar) and broadcast each lane first, which spills this tile and halves its speed.
    if (I >= 4)
    {
      const float* x0p = i0;
      const float* x1p = i1;
      const float* x2p = i2;
      const float* x3p = i3;
      const float* wq = wp;
      const int ldw = O * (int)sizeof(float);
      int n = I / 4;
    #define NAM_NEON_MLA8(WL, WH, LANE0, LANE1, LANE2, LANE3)                                                          \
      "vmla.f32 %q[a0l], " WL ", " LANE0 "\n\t"                                                                        \
      "vmla.f32 %q[a0h], " WH ", " LANE0 "\n\t"                                                                        \
      "vmla.f32 %q[a1l], " WL ", " LANE1 "\n\t"                                                                        \
      "vmla.f32 %q[a1h], " WH ", " LANE1 "\n\t"                                                                        \
      "vmla.f32 %q[a2l], " WL ", " LANE2 "\n\t"                                                                        \
      "vmla.f32 %q[a2h], " WH ", " LANE2 "\n\t"                                                                        \
      "vmla.f32 %q[a3l], " WL ", " LANE3 "\n\t"                                                                        \
      "vmla.f32 %q[a3h], " WH ", " LANE3 "\n\t"
    #define NAM_NEON_STEP_HEAD                                                                                         \
      "vld1.32 {d1}, [%[x0]]!\n\t"                                                                                     \
      "vld1.32 {d3}, [%[x1]]!\n\t"                                                                                     \
      "vld1.32 {d5}, [%[x2]]!\n\t"                                                                                     \
      "vld1.32 {d7}, [%[x3]]!\n\t"                                                                                     \
      "vld1.32 {d12-d15}, [%[w]], %[ldw]\n\t" NAM_NEON_MLA8("q4", "q5", "d0[0]", "d2[0]", "d4[0]", "d6[0]")          \
      "vld1.32 {d8-d11}, [%[w]], %[ldw]\n\t" NAM_NEON_MLA8("q6", "q7", "d0[1]", "d2[1]", "d4[1]", "d6[1]")           \
      "vld1.32 {d12-d15}, [%[w]], %[ldw]\n\t"
    #define NAM_NEON_STEP_TAIL                                                                                         \
      NAM_NEON_MLA8("q4", "q5", "d1[0]", "d3[0]", "d5[0]", "d7[0]")                                                    \
      NAM_NEON_MLA8("q6", "q7", "d1[1]", "d3[1]", "d5[1]", "d7[1]")
      __asm__ volatile(
        "vld1.32 {d0}, [%[x0]]!\n\t"
        "vld1.32 {d2}, [%[x1]]!\n\t"
        "vld1.32 {d4}, [%[x2]]!\n\t"
        "vld1.32 {d6}, [%[x3]]!\n\t"
        "vld1.32 {d8-d11}, [%[w]], %[ldw]\n\t"
        "subs %[n], %[n], #1\n\t"
        "beq 2f\n"
        "1:\n\t" NAM_NEON_STEP_HEAD
        "vld1.32 {d0}, [%[x0]]!\n\t"
        "vld1.32 {d2}, [%[x1]]!\n\t"
        "vld1.32 {d4}, [%[x2]]!\n\t"
        "vld1.32 {d6}, [%[x3]]!\n\t" NAM_NEON_MLA8("q4", "q5", "d1[0]", "d3[0]", "d5[0]", "d7[0]")
        "vld1.32 {d8-d11}, [%[w]], %[ldw]\n\t" NAM_NEON_MLA8("q6", "q7", "d1[1]", "d3[1]", "d5[1]", "d7[1]")
        "subs %[n], %[n], #1\n\t"
        "bne 1b\n"
        "2:\n\t" NAM_NEON_STEP_HEAD NAM_NEON_STEP_TAIL
        : [a0l] "+w"(a0l), [a0h] "+w"(a0h), [a1l] "+w"(a1l), [a1h] "+w"(a1h), [a2l] "+w"(a2l), [a2h] "+w"(a2h),
          [a3l] "+w"(a3l), [a3h] "+w"(a3h), [x0] "+r"(x0p), [x1] "+r"(x1p), [x2] "+r"(x2p), [x3] "+r"(x3p),
          [w] "+r"(wq), [n] "+r"(n)
        : [ldw] "r"(ldw)
        : "q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7", "cc", "memory");
    #undef NAM_NEON_MLA8
    #undef NAM_NEON_STEP_HEAD
    #undef NAM_NEON_STEP_TAIL
      i = (I / 4) * 4;
    }
  #else
    for (; i + 4 <= I; i += 4)
    {
      const float32x4_t x0 = vld1q_f32(i0 + i), x1 = vld1q_f32(i1 + i), x2 = vld1q_f32(i2 + i),
                        x3 = vld1q_f32(i3 + i);
    #define NAM_NEON_STEP(K)                                                                                           \
      {                                                                                                                \
        const float32x4_t wl = vld1q_f32(wp + (i + K) * O), wh = vld1q_f32(wp + (i + K) * O + 4);                      \
        a0l = vfmaq_laneq_f32(a0l, wl, x0, K);                                                                         \
        a0h = vfmaq_laneq_f32(a0h, wh, x0, K);                                                                         \
        a1l = vfmaq_laneq_f32(a1l, wl, x1, K);                                                                         \
        a1h = vfmaq_laneq_f32(a1h, wh, x1, K);                                                                         \
        a2l = vfmaq_laneq_f32(a2l, wl, x2, K);                                                                         \
        a2h = vfmaq_laneq_f32(a2h, wh, x2, K);                                                                         \
        a3l = vfmaq_laneq_f32(a3l, wl, x3, K);                                                                         \
        a3h = vfmaq_laneq_f32(a3h, wh, x3, K);                                                                         \
      }
      NAM_NEON_STEP(0)
      NAM_NEON_STEP(1)
      NAM_NEON_STEP(2)
      NAM_NEON_STEP(3)
    #undef NAM_NEON_STEP
    }
  #endif
    for (; i < I; i++)
    {
      const float32x4_t wl = vld1q_f32(wp + i * O), wh = vld1q_f32(wp + i * O + 4);
      a0l = vmlaq_n_f32(a0l, wl, i0[i]);
      a0h = vmlaq_n_f32(a0h, wh, i0[i]);
      a1l = vmlaq_n_f32(a1l, wl, i1[i]);
      a1h = vmlaq_n_f32(a1h, wh, i1[i]);
      a2l = vmlaq_n_f32(a2l, wl, i2[i]);
      a2h = vmlaq_n_f32(a2h, wh, i2[i]);
      a3l = vmlaq_n_f32(a3l, wl, i3[i]);
      a3h = vmlaq_n_f32(a3h, wh, i3[i]);
    }
  }
  finish<ACT, HEAD>(a, a0l, r0, f);
  finish<ACT, HEAD>(a, a0h, r0 + 4, f);
  finish<ACT, HEAD>(a, a1l, r0, f + 1);
  finish<ACT, HEAD>(a, a1h, r0 + 4, f + 1);
  finish<ACT, HEAD>(a, a2l, r0, f + 2);
  finish<ACT, HEAD>(a, a2h, r0 + 4, f + 2);
  finish<ACT, HEAD>(a, a3l, r0, f + 3);
  finish<ACT, HEAD>(a, a3h, r0 + 4, f + 3);
}

// 8 rows x 1 frame, for the frames left over.
template <Init INIT, Act ACT, bool HEAD>
static inline void tile8x1(const Args& a, const int r0, const int f)
{
  float32x4_t al = init_vec<INIT>(a, r0, f), ah = init_vec<INIT>(a, r0 + 4, f);
  for (int t = 0; t < a.ntaps; t++)
  {
    const Tap& tp = a.taps[t];
    const float* wp = tp.w + r0;
    const float* i0 = tp.in + (long)f * tp.ldi;
    for (int i = 0; i < tp.I; i++)
    {
      al = vmlaq_n_f32(al, vld1q_f32(wp + i * a.O), i0[i]);
      ah = vmlaq_n_f32(ah, vld1q_f32(wp + i * a.O + 4), i0[i]);
    }
  }
  finish<ACT, HEAD>(a, al, r0, f);
  finish<ACT, HEAD>(a, ah, r0 + 4, f);
}

template <Init INIT, Act ACT, bool HEAD>
void run_t(const Args& a)
{
  int f = 0;
  for (; f + 4 <= a.F; f += 4)
    for (int r0 = 0; r0 < a.O; r0 += 8)
      tile8x4<INIT, ACT, HEAD>(a, r0, f);
  for (; f < a.F; f++)
    for (int r0 = 0; r0 < a.O; r0 += 8)
      tile8x1<INIT, ACT, HEAD>(a, r0, f);
}

template <Init INIT>
void run_i(const Args& a)
{
  switch (a.act)
  {
    case Act::None: a.head ? run_t<INIT, Act::None, true>(a) : run_t<INIT, Act::None, false>(a); break;
    case Act::Tanh: a.head ? run_t<INIT, Act::Tanh, true>(a) : run_t<INIT, Act::Tanh, false>(a); break;
    case Act::Leaky: a.head ? run_t<INIT, Act::Leaky, true>(a) : run_t<INIT, Act::Leaky, false>(a); break;
  }
}

} // namespace detail

// Run it. a.O must pass supports().
inline void run(const Args& a)
{
  switch (a.init)
  {
    case Init::Zero: detail::run_i<Init::Zero>(a); break;
    case Init::Bias: detail::run_i<Init::Bias>(a); break;
    case Init::Accumulate: detail::run_i<Init::Accumulate>(a); break;
    case Init::SrcBias: detail::run_i<Init::SrcBias>(a); break;
  }
}

// out = init + sum_t W_t * in_t with a single input width I and stride ldi for every tap (ntaps <= 10).
inline void gemm(const int O, const int I, const int F, const int ntaps, const float* const* in, const int ldi,
                 const float* const* w, const Init init, const float* bias, float* out)
{
  Args a;
  a.O = O;
  a.F = F;
  a.ntaps = ntaps;
  for (int t = 0; t < ntaps; t++)
    a.taps[t] = Tap{in[t], ldi, I, w[t]};
  a.init = init;
  a.bias = bias;
  a.out = out;
  run(a);
}

// A whole WaveNet layer with 2 to 4 channels (A2 Lite and smaller), in one pass:
//   z   = act(conv bias + sum over taps of W_t * in_t + mixin weights * condition)
//   z is stored, head += z (when set), and out = in + layer-1x1 bias + L * z
// With so few channels the lanes run over frames instead: vld2q/vld3q/vld4q load 4 frames of interleaved channels
// straight into one vector per channel. Inputs, z, head and out all have column stride C; the condition is one
// dense channel.
struct SmallLayer
{
  int F = 0, ntaps = 0;
  const float* tap_in[16]; // column 0 of each tap's input block
  const float* tap_w[16]; // C x C weights, column-major
  const float* conv_bias = nullptr; // C, or none
  const float* mix_w = nullptr; // C x 1
  const float* cond = nullptr;
  Act act = Act::None;
  float slope = 0.0f;
  const float* in = nullptr; // the layer's input (residual)
  const float* l1_w = nullptr; // C x C, column-major
  const float* l1_b = nullptr; // C
  float* z = nullptr;
  float* head = nullptr;
  float* out = nullptr;
};

namespace detail
{
template <int C>
struct Frames4
{
  float32x4_t v[C];
};

template <int C>
static inline Frames4<C> load4(const float* p)
{
  Frames4<C> r;
  if constexpr (C == 1)
    r.v[0] = vld1q_f32(p);
  else if constexpr (C == 2)
  {
    const float32x4x2_t t = vld2q_f32(p);
    r.v[0] = t.val[0];
    r.v[1] = t.val[1];
  }
  else if constexpr (C == 3)
  {
    const float32x4x3_t t = vld3q_f32(p);
    r.v[0] = t.val[0];
    r.v[1] = t.val[1];
    r.v[2] = t.val[2];
  }
  else
  {
    const float32x4x4_t t = vld4q_f32(p);
    r.v[0] = t.val[0];
    r.v[1] = t.val[1];
    r.v[2] = t.val[2];
    r.v[3] = t.val[3];
  }
  return r;
}

template <int C>
static inline void store4(float* p, const Frames4<C>& r)
{
  if constexpr (C == 2)
    vst2q_f32(p, (float32x4x2_t{{r.v[0], r.v[1]}}));
  else if constexpr (C == 3)
    vst3q_f32(p, (float32x4x3_t{{r.v[0], r.v[1], r.v[2]}}));
  else
    vst4q_f32(p, (float32x4x4_t{{r.v[0], r.v[1], r.v[2], r.v[3]}}));
}

static inline float act1(const Act act, const float slope, const float x)
{
  if (act == Act::Tanh)
  {
    const float ax = x < 0 ? -x : x, x2 = x * x;
    const float ab = x + 0.814642734961073f * x * ax;
    return (x * (2.45550750702956f + 2.45550750702956f * ax + (0.893229853513558f + 0.821226666969744f * ax) * x2))
           / (2.44506634652299f + (2.44506634652299f + x2) * (ab < 0 ? -ab : ab));
  }
  if (act == Act::Leaky)
    return x > 0.0f ? x : slope * x;
  return x;
}

template <Act ACT>
static inline float32x4_t act4(const float32x4_t v, const float slope)
{
  if (ACT == Act::Tanh)
    return tanh4(v);
  if (ACT == Act::Leaky)
    return vmaxq_f32(v, vmulq_n_f32(v, slope));
  return v;
}

// The rest of the layer for one group of 4 frames, given its pre-activation sums (mixin not yet added).
template <int C, Act ACT>
static inline void small_finish4(const SmallLayer& a, Frames4<C>& z, const int f)
{
  const float32x4_t cv = vld1q_f32(a.cond + f);
  for (int o = 0; o < C; o++)
    z.v[o] = act4<ACT>(vmlaq_n_f32(z.v[o], cv, a.mix_w[o]), a.slope);
  store4<C>(a.z + f * C, z);
  if (a.head)
  {
    Frames4<C> h = load4<C>(a.head + f * C);
    for (int o = 0; o < C; o++)
      h.v[o] = vaddq_f32(h.v[o], z.v[o]);
    store4<C>(a.head + f * C, h);
  }
  Frames4<C> r = load4<C>(a.in + f * C);
  for (int o = 0; o < C; o++)
    r.v[o] = vaddq_f32(r.v[o], vdupq_n_f32(a.l1_b[o]));
  for (int i = 0; i < C; i++)
    for (int o = 0; o < C; o++)
      r.v[o] = vmlaq_n_f32(r.v[o], z.v[i], a.l1_w[i * C + o]);
  store4<C>(a.out + f * C, r);
}

template <int C, Act ACT>
static void small_layer_t(const SmallLayer& a)
{
  int f = 0;
  for (; f + 4 <= a.F; f += 4)
  {
    Frames4<C> z;
    for (int o = 0; o < C; o++)
      z.v[o] = vdupq_n_f32(a.conv_bias ? a.conv_bias[o] : 0.0f);
    for (int t = 0; t < a.ntaps; t++)
    {
      const Frames4<C> x = load4<C>(a.tap_in[t] + f * C);
      const float* w = a.tap_w[t];
      for (int i = 0; i < C; i++)
        for (int o = 0; o < C; o++)
          z.v[o] = vmlaq_n_f32(z.v[o], x.v[i], w[i * C + o]);
    }
    small_finish4<C, ACT>(a, z, f);
  }
  for (; f < a.F; f++)
  {
    float z[C];
    for (int o = 0; o < C; o++)
      z[o] = a.conv_bias ? a.conv_bias[o] : 0.0f;
    for (int t = 0; t < a.ntaps; t++)
      for (int i = 0; i < C; i++)
        for (int o = 0; o < C; o++)
          z[o] += a.tap_w[t][i * C + o] * a.tap_in[t][f * C + i];
    for (int o = 0; o < C; o++)
    {
      z[o] = act1(ACT, a.slope, z[o] + a.mix_w[o] * a.cond[f]);
      a.z[f * C + o] = z[o];
      if (a.head)
        a.head[f * C + o] += z[o];
    }
    for (int o = 0; o < C; o++)
    {
      float r = a.in[f * C + o] + a.l1_b[o];
      for (int i = 0; i < C; i++)
        r += a.l1_w[i * C + o] * z[i];
      a.out[f * C + o] = r;
    }
  }
}

template <int C>
static void small_layer_c(const SmallLayer& a)
{
  switch (a.act)
  {
    case Act::None: small_layer_t<C, Act::None>(a); break;
    case Act::Tanh: small_layer_t<C, Act::Tanh>(a); break;
    case Act::Leaky: small_layer_t<C, Act::Leaky>(a); break;
  }
}
} // namespace detail

namespace detail
{
template <int C>
static void conv_out1_t(const int F, const int ntaps, const Tap* taps, const float bias, float* out)
{
  int f = 0;
  for (; f + 4 <= F; f += 4)
  {
    // four accumulators (taps t mod 4) so the sum isn't one long chain of dependent adds
    float32x4_t acc[4] = {vdupq_n_f32(bias), vdupq_n_f32(0.0f), vdupq_n_f32(0.0f), vdupq_n_f32(0.0f)};
    for (int t = 0; t < ntaps; t++)
    {
      const Frames4<C> x = load4<C>(taps[t].in + f * C);
      for (int i = 0; i < C; i++)
        acc[t & 3] = vmlaq_f32(acc[t & 3], x.v[i], vld1q_dup_f32(taps[t].w + i));
    }
    vst1q_f32(out + f, vaddq_f32(vaddq_f32(acc[0], acc[1]), vaddq_f32(acc[2], acc[3])));
  }
  for (; f < F; f++)
  {
    float y = bias;
    for (int t = 0; t < ntaps; t++)
      for (int i = 0; i < C; i++)
        y += taps[t].w[i] * taps[t].in[f * C + i];
    out[f] = y;
  }
}
} // namespace detail

// A convolution with one output channel and 1 to 4 input channels (A2's head), lanes over frames. Each tap's input
// has column stride C; out is dense.
inline bool supports_out1(const int C)
{
  return C >= 1 && C <= 4;
}

inline void conv_out1(const int C, const int F, const int ntaps, const Tap* taps, const float bias, float* out)
{
  switch (C)
  {
    case 1: detail::conv_out1_t<1>(F, ntaps, taps, bias, out); break;
    case 2: detail::conv_out1_t<2>(F, ntaps, taps, bias, out); break;
    case 3: detail::conv_out1_t<3>(F, ntaps, taps, bias, out); break;
    default: detail::conv_out1_t<4>(F, ntaps, taps, bias, out); break;
  }
}

inline bool supports_small(const int C)
{
  return C >= 2 && C <= 4;
}

inline void small_layer(const int C, const SmallLayer& a)
{
  if (C == 2)
    detail::small_layer_c<2>(a);
  else if (C == 3)
    detail::small_layer_c<3>(a);
  else
    detail::small_layer_c<4>(a);
}

// In-place fast tanh (activations.h fast_tanh), four vectors per step so the long dependency chain of each overlaps
// the others.
inline void fast_tanh(float* data, const long size)
{
  long p = 0;
  for (; p + 16 <= size; p += 16)
  {
    const float32x4_t y0 = detail::tanh4(vld1q_f32(data + p)), y1 = detail::tanh4(vld1q_f32(data + p + 4)),
                      y2 = detail::tanh4(vld1q_f32(data + p + 8)), y3 = detail::tanh4(vld1q_f32(data + p + 12));
    vst1q_f32(data + p, y0);
    vst1q_f32(data + p + 4, y1);
    vst1q_f32(data + p + 8, y2);
    vst1q_f32(data + p + 12, y3);
  }
  for (; p + 4 <= size; p += 4)
    vst1q_f32(data + p, detail::tanh4(vld1q_f32(data + p)));
  for (; p < size; p++)
  {
    const float x = data[p], ax = x < 0 ? -x : x, x2 = x * x;
    const float ab = x + 0.814642734961073f * x * ax;
    data[p] = (x * (2.45550750702956f + 2.45550750702956f * ax + (0.893229853513558f + 0.821226666969744f * ax) * x2))
              / (2.44506634652299f + (2.44506634652299f + x2) * (ab < 0 ? -ab : ab));
  }
}

} // namespace neon
} // namespace nam
#endif
