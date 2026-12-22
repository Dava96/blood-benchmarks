# Lossless codec results

**Exploratory, shared VM.** [Blood source `4347b1be90`](https://github.com/anomalyco/blood/tree/4347b1be90bb0f1c08cd09d8eaeb232165c57ac7) (private), built with compiler v0.0.16. References: flac-1.5.0 and ffmpeg-9.1. One thread on CPU 2. Peak one-minute load: 1.57. These results are excluded from headline counts.

Each cell measures a fresh conversion in memory. Arrows show reference → Blood. Times are medians. The paired ratio and 95% interval come from bbench; above one favors Blood. A/A runs the reference twice. The verdict is the statistical result for the pair. Wide or bimodal controls make a lead less certain.

Each row passed exact sample comparison. The two FFV1 encoders emitted identical packets. Video sizes include each encoder’s configuration record for one frame. Peak RSS covers the process. Blood uses its default allocator; C uses glibc and the codec libraries.

| Input | Operation | ms | Ratio (95%) | A/A (95%) | Verdict | Encoded bytes | Max sample error | Peak MiB |
|:--|:--|--:|:--|:--|:--|--:|--:|--:|
| flac cd | decode | 8 → 8.11 | 0.98× [0.9, 1.01] | [0.91, 1.02] Inconclusive (OverlappingCi) | Inconclusive (OverlappingCi) | 549954 (input) | 0 | 4.05 → 3.52 |
| flac cd | encode vs level 0 | 6.36 → 10.6 | 0.6× [0.54, 0.72] | [0.92, 1.15] Inconclusive (Noisy) | Slower | 624957 → 588498 (-5.8338%) | 0 | 4.27 → 3.62 |
| flac cd | encode vs level 5 | 9.5 → 10.99 | 0.85× [0.76, 1.02] | [0.85, 1.03] Inconclusive (OverlappingCi) | Inconclusive (Bimodal) | 541531 → 588498 (+8.673%, larger) | 0 | 4.45 → 3.58 |
| ffv1 foreman | decode | 6.77 → 7.98 | 1.02× [0.62, 1.44] | [0.98, 1.02] Inconclusive (OverlappingCi) | Inconclusive (Bimodal) | 63367 (input) | 0 | 3.32 → 1.98 |
| ffv1 foreman | encode | 7.25 → 4.94 | 1.52× [1.35, 1.65] | [0.96, 1.1] Inconclusive (Noisy) | Faster | 63367 → 63351 (-0.0252%) | 0 | 6.74 → 1.97 |
| flac hd | decode | 29.8 → 27.42 | 1.07× [0.97, 1.17] | [0.99, 1.04] Inconclusive (OverlappingCi) | Inconclusive (Noisy) | 3476937 (input) | 0 | 10.4 → 9.95 |
| flac hd | encode vs level 0 | 24.69 → 34.72 | 0.68× [0.64, 0.74] | [0.96, 1.01] Inconclusive (OverlappingCi) | Slower | 3583505 → 3561437 (-0.6158%) | 0 | 10.71 → 10.1 |
| flac hd | encode vs level 5 | 34.27 → 35.21 | 1× [0.92, 1.07] | [0.93, 1.12] Inconclusive (OverlappingCi) | Inconclusive (OverlappingCi) | 3468682 → 3561437 (+2.6741%, larger) | 0 | 10.8 → 10.11 |
| ffv1 park | decode | 129.21 → 144.12 | 0.89× [0.83, 1.06] | [0.91, 1.04] Inconclusive (Noisy) | Inconclusive (Bimodal) | 1567770 (input) | 0 | 10.45 → 6.24 |
| ffv1 park | encode | 138.96 → 124.67 | 1.09× [1.03, 1.17] | [0.99, 1.02] Inconclusive (OverlappingCi) | Inconclusive (Noisy) | 1567770 → 1567754 (-0.001%) | 0 | 74.47 → 7.71 |
| ffv1 rush | decode | 89.69 → 96.92 | 0.92× [0.88, 0.99] | [0.97, 1.07] Inconclusive (OverlappingCi) | Inconclusive (BelowThreshold) | 979921 (input) | 0 | 9.88 → 5.74 |
| ffv1 rush | encode | 119.81 → 83.99 | 1.37× [1.34, 1.49] | [0.9, 1.6] Inconclusive (Bimodal) | Faster | 979921 → 979905 (-0.0016%) | 0 | 73.89 → 5.73 |
| flac speech | decode | 16.61 → 16 | 1.06× [0.93, 1.15] | [0.99, 1.02] Inconclusive (OverlappingCi) | Inconclusive (Bimodal) | 1152693 (input) | 0 | 6.19 → 5.72 |
| flac speech | encode vs level 0 | 15.16 → 21.35 | 0.73× [0.61, 0.85] | [0.96, 1.11] Inconclusive (Noisy) | Slower | 1733947 → 1358312 (-21.6636%) | 0 | 6.92 → 5.98 |
| flac speech | encode vs level 5 | 18.9 → 19.81 | 0.94× [0.9, 1.05] | [0.99, 1.03] Inconclusive (OverlappingCi) | Inconclusive (Noisy) | 1129406 → 1358312 (+20.2678%, larger) | 0 | 6.62 → 5.98 |

[Method and inputs](BUILD.md) · [Raw samples](../../results/v0.0.16/lossless.json)
