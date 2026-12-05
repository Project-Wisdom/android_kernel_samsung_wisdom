# Official KernelSU Upstream Tracking

- Upstream Repository: `https://github.com/tiann/KernelSU.git`
- Upstream Branch / Commit: `main` @ `3435170b47730b49f13ef7523db479bb6ea727d0` (`rev-list --count = 2748`)
- Pinned Driver Version: `KSU_VERSION=32748` (`30000 + 2748`), UAPI Version `6` (backward-compatible with official `v3.3.1` Manager APK `KernelSU_v3.3.1_32680-release.apk` and `ksud`)
- Import Date: `2026-12-05`
- License: `GPL-2.0-only` (headers under `include/uapi/` are `GPL-2.0-only WITH Linux-syscall-note`)
- Target Device: Samsung Galaxy Tab A 8.0 with S-Pen (`SM-P205` / `wisdom`)
- Kernel Version: Linux `5.10.276` ARM64 (`android12-5.10-lts`)
- Integration Mode: Built-in `CONFIG_KSU=y` with official runtime syscall/tracepoint/kprobe/LSM hooks (zero core kernel `.c` patches; `CONFIG_KSU_DEBUG=n`, `CONFIG_KSU_DISABLE_MANAGER=n`, `CONFIG_KSU_DISABLE_POLICY=n`)
- Expected Manager Package: `me.weishu.kernelsu`
- Expected Manager Signature Size: `0x033b`
- Expected Manager Signature Hash: `c371061b19d8c7d7d6133c6a9bafe198fa944e50c1b31c9d8daa8d7f1fc2d2d6`

## Local Vendoring Adjustments

1. Dereferenced upstream symlink `kernel/include/uapi -> ../../uapi` by copying the 6 real headers from `uapi/*.h` into `drivers/kernelsu/include/uapi/`.
2. Omitted out-of-tree/IDE helper files (`Makefile`, `.clang*`, `.gitignore`, `.vscode/`, `build-all*.sh`, `setup.sh`, `tools/`, and `preinit/runner/`).
3. In `drivers/kernelsu/Kbuild`:
   - Explicitly set `ccflags-y += -DKSU_NO_PREINIT` to keep clean and incremental builds deterministic and save ~66 KiB of `.init.rodata` for the 38 MiB `recovery.img` 99% size budget.
   - Pinned `KSU_VERSION ?= 32748` so in-tree builds without a nested `.git` directory never fall back to `KSU_VERSION=16`.
