# FM demodulation performance

The I/Q fusion design takes inspiration from [C5VRX Triversity](https://github.com/Twotoz/triversity).

The Cortex-M7 path packs Q13 complex weights once per block. It uses signed dual-halfword operations for complex mixing, power, correlation and the FM phase inputs. Combining still truncates each branch before adding. The seven FIR taps, DC coefficients, M2M4 sampling cadence, weight estimator, SNR selection threshold and FM atan table retain their existing math. Classic uses measured SNR and has no covariance loop.

## Host and ARM-emulated results

The comparison covered 786,432 FM output bytes with one, two and four antennas, Classic and Fusion, random I/Q, fading tones, 16-bit extremes and stream gaps. The optimized output matched the previous version byte for byte both on the host and in ARM emulation.

The second test compiled Cortex-M7 Thumb code with Clang `-Os`, fixed the number of antennas, and counted the guest instruction steps taken by QEMU from entry to return of the demodulator, including the block-rate estimator. It used 2,048 samples per mode. Input generation and the driver loop were excluded.

| Mode | Mean steps/sample before | Mean steps/sample after | p95 after | Max after |
|---|---:|---:|---:|---:|
| FM discriminator, no DC or FIR | 60.23 | 54.23 | 55 | 55 |
| FM single | 161.98 | 110.68 | 112 | 112 |
| Classic dual | 241.98 | 188.95 | 205 | 1,403 |
| Fusion dual | 286.38 | 218.26 | 236 | 2,079 |
| Fusion quad | 444.60 | 355.52 | 425 | 3,768 |

The largest steps per sample occur at weight updates and during initial acquisition. These are emulated guest instruction counts, not retired hardware instructions or cycles. The release hook may inline and lay out code differently from the test harness. The trace excludes the real ring copy, USB transfer, radio service work and interrupts. In particular it does not establish that dual or quad Fusion can keep up with 15.36 MS/s on a Sparrow AP.

## Acceptance on goggles

Start with dual. For each of Classic and Fusion, use a steady VTX first, then repeat with changing signal strength and antenna fades. Confirm format `FM_S8`, stable cadence, and zero increments per reporting interval for `st_drops`, `st_skipped` or `st_req_err` during steady reception. Check the per-block sample indices or gap indication too, since an upstream gap can occur before the daemon counters see a drop. Compare the receiver's ingest rate and worst-block completion time with the 15.36 MS/s stream budget. Validate quad separately, including the four-chain I/Q layout.

If dual misses that budget, measure the weight-update cost and receive-path load separately. A slower or sparser estimator is a quality trade-off to validate against real I/Q before changing the defaults.
