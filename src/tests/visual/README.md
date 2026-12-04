# Visual coverage of the DXUP test suites

What the automated tests can see of wrong pixels, and the tools that keep the
audit honest. A magenta frame, missing geometry, a wrong blend, a wrong mip, a
broken resolve, a shifted image, sRGB twice, a stale buffer: invisible to an exit code.

## What the audit found

- `dx11_test_app` registers 224 tests. `assertion_census.py` counts 68 that
  assert a colour pixel in their own body, 83 that map, lock or wait on a
  resource, 36 that are silent but start a child which may look, and 37 that
  assert nothing but HRESULTs and timings. The file holds 82 `expectTexturePixel`
  and 26 `readBackPixel` occurrences (grep -ow): the typical check is one texel
  with a tolerance of 0 to 16, and `testTriangleRaster` compares 1 of 16384
  texels (`src/tests/dx11_test_app.cpp:2205`, `:2266`).
- The Direct3D 9 suite is the opposite shape: 76 scenes compared as whole 64x48
  frames, per pixel, against Windows' own Direct3D 9 in one process
  (`src/tests/d3d9_test_app.cpp:5689-5698`). Across the 30 ids: 1 pixel-exact, 0
  pixel-tolerant, 8 image-diff, 18 sampled, 3 unverified, 1 vendor-scoped.
- An entry is scored at its weakest api (`per_api`); `vendors` records evidence
  that holds on one vendor only, which is why v30 is sampled: its Direct3D 11
  half is one texel per test, its legacy half a frame.
- No frame comparison uses only a tolerance: each also lets 15 of 3072 pixels differ.

## The holes that matter

1. `dxgi.sdrGamma` is never read back; the test only proves the swap chain still
   describes 8-bit buffers (`src/tests/dx11_test_app.cpp:26012-26014`).
2. Forced anisotropy and LOD bias only get `GetDesc` checked, never the image
   (`:10441`, `:23759`); no `.cpp` under `src/tests` sets `ALPHA_TO_COVERAGE`.
3. No test renders a scene twice, so nothing compares two DXUP frames.
4. Seven Direct3D 9 scenes print as skip, not failed, on a non-NVIDIA GPU
   (`src/tests/d3d9_test_app.cpp:4975-4983`, `:5699`); v28 is scored at that scope.
5. CI builds all four legacy programs (`enable_ddraw` defaults to true) and runs
   none: the build workflow only builds, `run_dx11_tests.ps1` runs `dx11_test_app`.

## Running the tools

    python src/tests/visual/visual_coverage.py --manifest src/tests/visual/visual_manifest.json
    # 0 clean, 1 unverified or stale, 2 usage error. --strict also fails sampled and
    # vendor-scoped ids. The three known holes are named here rather than hidden:
    python src/tests/visual/visual_coverage.py --manifest ... \
      --allow-unverified v12.srgb_gamma,v19.sampler_overrides,v29.capture_determinism
    python src/tests/visual/visual_compare.py --reference a.ppm --current b.ppm \
      --tolerance 2 --max-differing-pct 0.5 --tile 16 --json out.json --diff-image diff.ppm
    # 0 identical, 1 corruption, 2 unreadable/size mismatch/unwritable output. The
    # tolerance is per scene (2, 3, 6, 20, 80 in kScenes) and PPM carries no alpha.
    python src/tests/visual/assertion_census.py   # the split quoted above

## The single most important instruction

A visual verdict is only valid on the hardware and driver the reference came
from. A stored image is one driver's answer to a question the specification
leaves partly open: sample patterns, filter precision, video processor taps and
float behaviour differ between vendors and versions, so an image captured here is
a false alarm elsewhere. That is why the Direct3D 9 and 8 suites compare
in-process against Windows' own runtime, and a `.ref` only means something on the
machine it is compared on.

Line numbers in a note are illustrative; the symbol and its `line` anchor are the contract.
