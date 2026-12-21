/* Cab IR convolution: zero-latency, uniformly partitioned (overlap-save) FFT convolution.
 *
 * The IR is split into P-sample partitions. Partition 0 runs as a direct convolution, sample by sample, so the output
 * has no added latency. Partitions 1..K-1 run in the frequency domain: every P input samples, the last 2P inputs go
 * through one FFT into a frequency-domain delay line, and the next P samples of their combined output come from one
 * sum of K-1 spectrum products and one inverse FFT. Partition k only needs input at least kP samples old, so that
 * output is ready before it is needed.
 *
 * For a 4096-sample IR this is about 128 + 3 * 2 * (256 log2 256) / 128 + 31 * 129 * 4 / 128 ~ 400 multiply-adds a
 * sample, against 4096 for the direct form. configure() allocates and is meant for the loading thread; process() does
 * not allocate. */
#pragma once

#include <cmath>
#include <complex>
#include <cstring>
#include <vector>

class CabConv {
public:
    static constexpr int P = 128;   /* partition size */
    static constexpr int N = 2 * P; /* FFT size */
    static constexpr int B = P + 1; /* spectrum bins kept (the input is real) */

    /* Set the IR (any length; empty = silence) and clear the state. */
    void configure(const float *ir, int len) {
        if (len < 0) len = 0;
        K = (len + P - 1) / P;
        if (K < 1) K = 1;
        init_fft();
        /* partition 0, time-reversed so the direct part is a forward dot product */
        h0.assign(P, 0.f);
        for (int i = 0; i < P && i < len; i++) h0[P - 1 - i] = ir[i];
        /* partitions 1..K-1: spectra of [h_k, zeros], with the inverse FFT's 1/N folded in */
        const size_t planes = (size_t)(K > 1 ? K - 1 : 0) * B;
        Hr.assign(planes, 0.f);
        Hi.assign(planes, 0.f);
        std::vector<cpx> t(N);
        for (int k = 1; k < K; k++) {
            for (int i = 0; i < N; i++) {
                int j = k * P + i;
                t[i] = cpx(i < P && j < len ? ir[j] / (float)N : 0.f, 0.f);
            }
            fft(t.data(), false);
            for (int b = 0; b < B; b++) {
                Hr[(size_t)(k - 1) * B + b] = t[b].real();
                Hi[(size_t)(k - 1) * B + b] = t[b].imag();
            }
        }
        Xr.assign(planes, 0.f);
        Xi.assign(planes, 0.f);
        work.assign(N, cpx(0, 0));
        accr.assign(B, 0.f);
        acci.assign(B, 0.f);
        hist.assign(2 * P, 0.f);
        frame.assign(2 * P, 0.f);
        tail.assign(P, 0.f);
        pos = 0;
        w = 0;
        fdl_head = 0;
    }

    void process(float *buf, int n) {
        const float *h = h0.data();
        for (int s = 0; s < n; s++) {
            const float x = buf[s];
            /* direct part: hist is a mirrored ring of the last P inputs, so the window is contiguous */
            hist[w] = x;
            hist[w + P] = x;
            const float *win = hist.data() + w + 1;
            float y = 0.f;
            for (int i = 0; i < P; i++) y += h[i] * win[i];
            if (++w == P) w = 0;

            frame[P + pos] = x;
            buf[s] = y + tail[pos];
            if (++pos == P) {
                pos = 0;
                if (K > 1) step();
                std::memmove(frame.data(), frame.data() + P, P * sizeof(float));
            }
        }
    }

private:
    using cpx = std::complex<float>;
    int K = 1, pos = 0, w = 0, fdl_head = 0;
    std::vector<float> h0, hist, frame, tail;
    /* spectra as separate real and imaginary planes, so the multiply-accumulate over bins vectorizes */
    std::vector<float> Hr, Hi, Xr, Xi, accr, acci;
    std::vector<cpx> work, tw, twi;
    std::vector<int> rev;

    /* A full frame of P inputs is in: add its spectrum to the delay line and make the next frame's tail output. */
    void step() {
        for (int i = 0; i < N; i++) work[i] = cpx(frame[i], 0.f);
        fft(work.data(), false);
        fdl_head = fdl_head == 0 ? K - 2 : fdl_head - 1; /* newest spectrum at fdl_head, older ones after it */
        float *xr0 = &Xr[(size_t)fdl_head * B], *xi0 = &Xi[(size_t)fdl_head * B];
        for (int b = 0; b < B; b++) { xr0[b] = work[b].real(); xi0[b] = work[b].imag(); }
        float *ar = accr.data(), *ai = acci.data();
        for (int b = 0; b < B; b++) ar[b] = ai[b] = 0.f;
        for (int k = 1; k < K; k++) { /* partition k times the input spectrum k-1 frames older than the newest */
            int slot = fdl_head + (k - 1);
            if (slot >= K - 1) slot -= K - 1;
            const float *xr = &Xr[(size_t)slot * B], *xi = &Xi[(size_t)slot * B];
            const float *hr = &Hr[(size_t)(k - 1) * B], *hi = &Hi[(size_t)(k - 1) * B];
            for (int b = 0; b < B; b++) {
                ar[b] += xr[b] * hr[b] - xi[b] * hi[b];
                ai[b] += xr[b] * hi[b] + xi[b] * hr[b];
            }
        }
        for (int b = 0; b < B; b++) work[b] = cpx(ar[b], ai[b]);
        for (int b = B; b < N; b++) work[b] = cpx(ar[N - b], -ai[N - b]);
        fft(work.data(), true);
        for (int i = 0; i < P; i++) tail[i] = work[P + i].real(); /* overlap-save: the second half is valid */
    }

    void init_fft() {
        tw.resize(N / 2);
        twi.resize(N / 2);
        for (int i = 0; i < N / 2; i++) {
            double a = -2.0 * M_PI * i / N;
            tw[i] = cpx((float)std::cos(a), (float)std::sin(a));
            twi[i] = std::conj(tw[i]);
        }
        rev.resize(N);
        int bits = 0;
        while ((1 << bits) < N) bits++;
        for (int i = 0; i < N; i++) {
            int r = 0;
            for (int b = 0; b < bits; b++) r |= ((i >> b) & 1) << (bits - 1 - b);
            rev[i] = r;
        }
    }

    /* In-place radix-2 FFT of size N; inverse is unscaled (the 1/N is folded into H). */
    void fft(cpx *a, bool inverse) const {
        for (int i = 0; i < N; i++)
            if (i < rev[i]) std::swap(a[i], a[rev[i]]);
        const cpx *w = inverse ? twi.data() : tw.data();
        for (int len = 2; len <= N; len <<= 1) {
            const int half = len >> 1, step = N / len;
            for (int i = 0; i < N; i += len)
                for (int j = 0; j < half; j++) {
                    const cpx t = w[j * step];
                    const cpx u = a[i + j], v = a[i + j + half] * t;
                    a[i + j] = u + v;
                    a[i + j + half] = u - v;
                }
        }
    }
};
