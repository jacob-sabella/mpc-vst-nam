/* Cab IR convolution: zero-latency, uniformly partitioned (overlap-save) FFT convolution.
 *
 * The IR is split into P-sample partitions. Partition 0 runs as a direct convolution, sample by sample, so the output
 * has no added latency. Partitions 1..K-1 run in the frequency domain: every P input samples, the last 2P inputs go
 * through one FFT into a frequency-domain delay line, and the next P samples of their combined output come from one
 * sum of K-1 spectrum products and one inverse FFT. Partition k only needs input at least kP samples old, so that
 * output is ready before it is needed.
 *
 * The FFTs are real: N real samples go through one N/2-point complex FFT. For a 4096-sample IR this is a few hundred
 * multiply-adds a sample, against 4096 for the direct form. configure() allocates and is meant for the loading thread; process() does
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
    static constexpr int M = N / 2; /* a real N-point FFT runs as one M-point complex FFT */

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
        std::vector<float> t(N);
        work.assign(M, cpx(0, 0));
        spec.assign(B, cpx(0, 0));
        for (int k = 1; k < K; k++) {
            for (int i = 0; i < N; i++) {
                int j = k * P + i;
                t[i] = i < P && j < len ? ir[j] / (float)N : 0.f;
            }
            real_fft(t.data(), spec.data());
            for (int b = 0; b < B; b++) {
                Hr[(size_t)(k - 1) * B + b] = spec[b].real();
                Hi[(size_t)(k - 1) * B + b] = spec[b].imag();
            }
        }
        Xr.assign(planes, 0.f);
        Xi.assign(planes, 0.f);
        accr.assign(B, 0.f);
        acci.assign(B, 0.f);
        hist.assign(2 * P, 0.f);
        frame.assign(2 * P, 0.f);
        out.assign(N, 0.f);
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
    std::vector<float> h0, hist, frame, tail, out;
    /* spectra as separate real and imaginary planes, so the multiply-accumulate over bins vectorizes */
    std::vector<float> Hr, Hi, Xr, Xi, accr, acci;
    std::vector<cpx> work, spec, tw, twi;
    std::vector<int> rev;

    /* A full frame of P inputs is in: add its spectrum to the delay line and make the next frame's tail output. */
    void step() {
        real_fft(frame.data(), spec.data());
        fdl_head = fdl_head == 0 ? K - 2 : fdl_head - 1; /* newest spectrum at fdl_head, older ones after it */
        float *xr0 = &Xr[(size_t)fdl_head * B], *xi0 = &Xi[(size_t)fdl_head * B];
        for (int b = 0; b < B; b++) { xr0[b] = spec[b].real(); xi0[b] = spec[b].imag(); }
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
        for (int b = 0; b < B; b++) spec[b] = cpx(ar[b], ai[b]);
        real_ifft(spec.data(), out.data());
        std::memcpy(tail.data(), out.data() + P, P * sizeof(float)); /* overlap-save: the second half is valid */
    }

    void init_fft() {
        tw.resize(N / 2);
        twi.resize(N / 2);
        for (int i = 0; i < N / 2; i++) {
            double a = -2.0 * M_PI * i / N;
            tw[i] = cpx((float)std::cos(a), (float)std::sin(a));
            twi[i] = std::conj(tw[i]);
        }
        rev.resize(M);
        int bits = 0;
        while ((1 << bits) < M) bits++;
        for (int i = 0; i < M; i++) {
            int r = 0;
            for (int b = 0; b < bits; b++) r |= ((i >> b) & 1) << (bits - 1 - b);
            rev[i] = r;
        }
    }

    /* Spectrum (bins 0..M) of N real samples, through one M-point complex FFT of the even/odd pairs. */
    void real_fft(const float *x, cpx *X) {
        for (int n = 0; n < M; n++) work[n] = cpx(x[2 * n], x[2 * n + 1]);
        fft(work.data(), false);
        for (int k = 0; k <= M; k++) {
            const cpx zk = work[k % M], zm = std::conj(work[(M - k) % M]);
            const cpx even = 0.5f * (zk + zm), odd = cpx(0.f, -0.5f) * (zk - zm);
            X[k] = even + (k < M ? tw[k] : cpx(-1.f, 0.f)) * odd;
        }
    }

    /* N real samples from spectrum bins 0..M, unscaled (the 1/N is folded into H). */
    void real_ifft(const cpx *X, float *x) {
        for (int k = 0; k < M; k++) {
            const cpx xk = X[k], xm = std::conj(X[M - k]);
            work[k] = (xk + xm) + cpx(0.f, 1.f) * ((xk - xm) * twi[k]);
        }
        fft(work.data(), true);
        for (int n = 0; n < M; n++) {
            x[2 * n] = work[n].real();
            x[2 * n + 1] = work[n].imag();
        }
    }

    /* In-place radix-2 complex FFT of size M (twiddles from the N-point table); inverse is unscaled. */
    void fft(cpx *a, bool inverse) const {
        for (int i = 0; i < M; i++)
            if (i < rev[i]) std::swap(a[i], a[rev[i]]);
        const cpx *w = inverse ? twi.data() : tw.data();
        for (int len = 2; len <= M; len <<= 1) {
            const int half = len >> 1, step = N / len;
            for (int i = 0; i < M; i += len)
                for (int j = 0; j < half; j++) {
                    const cpx t = w[j * step];
                    const cpx u = a[i + j], v = a[i + j + half] * t;
                    a[i + j] = u + v;
                    a[i + j + half] = u - v;
                }
        }
    }
};
