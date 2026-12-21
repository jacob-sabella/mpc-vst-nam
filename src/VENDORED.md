# Vendored code

| Path | Upstream | Version | License |
|---|---|---|---|
| `NeuralAmpModelerCore/NAM/` | [sdatkinson/NeuralAmpModelerCore](https://github.com/sdatkinson/NeuralAmpModelerCore) | `98e6836` (main, 0.7.0 untagged: "Document building and testing Core tools from the repository root (#364)") | MIT (`NeuralAmpModelerCore/LICENSE`) |
| `NeuralAmpModelerCore/Dependencies/eigen/` | [Eigen](https://gitlab.com/libeigen/eigen), NAM core's submodule | `bc3b39870` (before-3.4-1474) | MPL2 (`COPYING.*`) |
| `NeuralAmpModelerCore/Dependencies/nlohmann/` | [nlohmann/json](https://github.com/nlohmann/json) single header, NAM core's copy | 3.12.0, as shipped in `98e6836` | MIT |

Only what the build uses was copied: the core's `NAM/` sources, Eigen's `Eigen/` and
`unsupported/Eigen/` header trees (`NAM/linear.cpp` uses `unsupported/Eigen/FFT`), and `json.hpp`.
The core's other submodule (AudioDSPTools) and its tools, tests and CMake files are left out.

## Local patch: NEON kernels for A1 and A2 on the MPC's ARM CPUs

The core is upstream's except for this, marked `mpc-vst-nam` in the source. Standard A1 took about a full Cortex-A17
core with upstream's code, so it crackled on Gen1 MPCs.

- `NAM/neon_gemm.h` (new): an 8-output-channel by 4-frame NEON micro-kernel for 8- and 16-channel layers. On armv7
  the inner loop is inline assembly (VMLA by scalar, with loads scheduled ahead of use), because compilers turn
  `vmlaq_lane_f32` into VFMA plus a lane broadcast there and spill the tile. It also has a vectorized `fast_tanh`
  (13 operations, one Newton step on the reciprocal: within 1e-5 of the scalar one, which is itself 3e-3 from tanh).
- `NAM/conv1d.*`, `NAM/dsp.*`: Conv1D and Conv1x1 use the kernel for 8/16 output channels, and expose their taps to
  a caller that fuses them (`NeonTaps`, `NeonTap`, `NeonBias`).
- `NAM/wavenet/detail.h`, `NAM/wavenet/model.cpp`: a layer of the A1/A2 shape (no gating, FiLM or head 1x1; a
  layer 1x1; fast tanh or leaky ReLU) runs as two NEON passes instead of seven: convolution taps, input mixin, bias,
  activation and the head sum in one, layer 1x1, bias and residual in the other.
- `NAM/activations.h`: `ActivationFastTanh` uses the vectorized tanh; `ActivationLeakyReLU` gets a slope getter.
- `NAM/neon_gemm.h` also has two kernels for A2's small shapes, with frames in the NEON lanes: `small_layer`, a whole
  layer with 2 to 4 channels in one pass (taps, mixin, bias, activation, head sum, layer 1x1 and residual), and
  `conv_out1`, a convolution with one output channel (A2's head). On a Key 37 they take A2 Lite from about 15% of a
  core to about 10% in the plugin.

Everything else, including x86 builds and any layer shape the kernel doesn't take, runs upstream's code. Output
matches upstream's on the bench models to -82 dB (A1 feather) or better, and on 31 device captures to -83 dB or better.

To update: copy the same paths from a newer NeuralAmpModelerCore checkout (with submodules), rebuild,
carry the patch over (`git diff` on the files above), and re-run the CPU bench from the README before shipping.
