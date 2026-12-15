# QNX 8.0 (QEMU) run notes

What produced the `*_qnx8.json`, `pidin_qnx8.txt`, `dev_bhukampa_status.json` and `gorkha_qnx8_capture.jsonl.gz` files.

* Guest: QNX SDP 8.0 `x86_64` image built with `mkqnximage --type=qemu --arch=x86_64` (1 CPU, 1 GB RAM, virtio-net, user-mode networking with host ports 2222 to 22 and 9100 to 9100). Binaries built with `qcc` 12.2.0 (`make qnx-x86_64`) and deployed with `scripts/deploy_qemu.sh`.
* Host: Windows 11, QEMU 11.1.0. **No hardware acceleration**: the WHPX accelerator failed on this machine ("Unexpected VP exit code 4"), so the guest ran under QEMU's TCG software CPU emulation. Absolute latencies therefore describe an emulated CPU, not real hardware and not a Raspberry Pi 5.
* Every file's `runtime` field is `qnx8-qemu`, read from the target's own status document. The harness refuses to save a result otherwise.
* Harness: `scripts/bench.py --mode qnx` over key-based ssh. Run at speed 1x. `git_commit` in the files is the repo HEAD when the run started; all runs used the `sensord` fixed-priority channel fix (commit `2d39530`), whose source was committed after the scenario and storm runs started.

## Things the numbers do not show

* **`sensord` 100 Hz pacing was not held in this emulation.** `sensord` reports its own tick lateness as seconds-scale (average about 14 s in the baseline run). The likely cause is the guest timer under software emulation delivering the 10 ms pulses coarsely, so pulses merge. This is a hypothesis, not verified. The per-frame `sample_to_detect` and `detect_to_quorum` latencies are measured per frame by the daemons and do not depend on that pacing, but do not read these files as evidence of a stable 100 Hz cadence.
* **Recovery times are much slower than the host simulation** (about 60 to 110 ms death to spawn, versus 6 to 8 ms on the host). This is emulation overhead on a single emulated CPU, not a property of the design on real hardware.
* **Storm test used 2 storm threads** against 1 guest CPU. It shows real `SCHED_FIFO` isolation inside the guest (`realtime_priorities_granted: true`), not isolation on bare metal.
* **`detect_to_quorum` has only 10 samples** per condition, so its percentiles are coarse.
