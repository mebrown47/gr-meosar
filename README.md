# gr-meosar

**GNU Radio 3.10 Out-Of-Tree (OOT) decoder block for Cospas-Sarsat MEOSAR L-band downlinks** — MIT-licensed, clean-room C11 DSP core with zero external DSP dependencies (`libm` + `libc` only).

Drop **MEOSAR L-Band Decoder** into any GNU Radio Companion (GRC) flowgraph between your SDR source and the I/O sink of your choice:

```text
[Any SDR / File Source (complex)] ---> [MEOSAR L-Band Decoder] --out---> [Message Debug / Socket PDU / ZMQ / File]
                                                               --diag--> [Stats & Sub-Threshold Diagnostics]
```

## Features

- **Dual-constellation L-band MEOSAR reception:**
  - **Galileo SAR:** `1544.04 – 1544.16 MHz`
  - **GLONASS-K SAR:** `1544.84 – 1544.96 MHz`
  - Automatic internal decimation (`samp_rate >= 125 kS/s`, no external resampler required).
- **FGB + SGB decoding:**
  - Coherent CW detector, Doppler/drift estimation, Chase-II soft BCH decoding, cross-relay combining, and weak-burst repeat combining for First-Generation Beacons (C/S T.001).
  - Multi-threaded PMF-FFT acquisition and demodulation for Second-Generation Beacons (C/S T.018).
- **Built-in 406 MHz beacon field decoding (`dec406`):**
  - Expands raw 406 MHz frame hex into Country, Protocol, 15/23-Hex ID, Identification (Call Sign / Aircraft Address / MMSI / Orbitography), and reported GPS Position (`lat`/`lon`).
- **Three output formats (GRC dropdown):**
  - **`Pretty Text`** — clean human-readable beacon cards for `Message Debug` (`print`) in the field.
  - **`PMT Dict`** — native GNU Radio PMT dictionary for custom Python/GR message blocks.
  - **`JSON PDU`** — UTF-8 JSON `u8vector` PDU (`cons(meta, u8vector)`) ready for `Socket PDU` (UDP/TCP), `ZMQ PUB Message Sink`, or `PDU to Tagged Stream -> File Sink`.
- **Zero GNU Radio C++ ABI fragility:** Pure-Python GNU Radio block calling a standalone C11 shared library (`libmeosar.so`) via zero-copy `ctypes`, with a clean-room MIT AVX2/SIMD FFT (no FFTW3 required).

## Quick Install (Linux / Raspberry Pi / radioconda)

Requires GNU Radio `>= 3.10`, `cmake`, a C11 compiler (`gcc`/`clang`), and `numpy`.

On Ubuntu / Debian:
```bash
sudo apt install build-essential cmake gnuradio
```

Then build and install for your user (no `sudo` needed):
```bash
git clone https://github.com/mebrown47/gr-meosar.git
cd gr-meosar
./install.sh
```

`install.sh` compiles `libmeosar.so` and `dec406_hex`, installs the `gnuradio.meosar` Python module and GRC block YAML (`~/.grc_gnuradio/meosar_decoder.block.yml`), and runs an automatic self-test.

To verify at any time (including a synthetic end-to-end 406 MHz L-band beacon decode):
```bash
python3 -m gnuradio.meosar.selftest
python3 tests/test_standalone.py
```

To uninstall cleanly:
```bash
./uninstall.sh
```

## Quick Start in GNU Radio Companion

Open one of the included flowgraphs (uses GNU Radio 3.10's built-in `Soapy` blocks):

```bash
# Live RTL-SDR -> Pretty Text printed straight to console
gnuradio-companion examples/meosar_rtlsdr_soapy.grc

# Live SDR -> JSON PDU over UDP (listen with: nc -ul 5406)
gnuradio-companion examples/meosar_udp_soapy.grc
```

Or build your own flowgraph by dragging **MEOSAR L-Band Decoder** from category **`[MEOSAR]`**.

## Recommended SDR Settings

| SDR | Sample Rate | Center Freq | Bands | Notes |
| --- | --- | --- | --- | --- |
| RTL-SDR (R820T2 / Blog V3/V4) | `2.56 MS/s` | `1544.5 MHz` | `galileo,glonass` | `2.56 MS/s` avoids USB drops vs `2.5 MS/s`; gain ~`40 dB`; enable Bias Tee if using an active L-band patch/LNA |
| Airspy Mini / R2 | `2.5` or `3.0 MS/s` | `1544.5 MHz` | `galileo,glonass` | Covers both bands cleanly |
| HackRF One | `2.0` or `4.0 MS/s` | `1544.5 MHz` | `galileo,glonass` | `2.0 MS/s` covers both bands (`1543.5–1545.5 MHz`) |
| PlutoSDR / USRP / BladeRF | `2.5 MS/s` | `1544.5 MHz` | `galileo,glonass` | Works directly at native rate |
| Any narrowband SDR (single band) | `250 kS/s` | `1544.1 MHz` | `galileo` | Or `1544.9 MHz` with `glonass` |

**Antenna tip:** A 1544 MHz RHCP patch + LNA with clear sky view yields the strongest reception, though even a simple quarter-wave whip near a window can decode stronger Galileo and GLONASS-K relays.

## Notes for Testers

- **Initial latency:** MEOSAR bursts are processed in overlapped 8-second windows, so expect ~10 seconds after pressing **Run** before the first bursts appear.
- **CPU load:** Both FGB and SGB decoders are enabled by default. On low-power SBCs (e.g., Raspberry Pi), you can set **SGB Decoder = Disabled (FGB Only)** or reduce **SGB Threads** to `2`.
- **File playback:** Set **Input Mode = File Playback (Back-pressure + Flush)** when feeding a `File Source` (and keep `Live SDR` for hardware SDR sources).
- **Reporting feedback:** Please include your OS, GNU Radio version (`gnuradio-config-info --version`), SDR model + sample rate, antenna/LNA setup, and whether you received Galileo/GLONASS-K bursts.

## License

MIT License — see [LICENSE](LICENSE) and [NOTICE](NOTICE).
`third_party/dec406/` is included under the MIT License (Copyright 2026 Fabrice Morel).
