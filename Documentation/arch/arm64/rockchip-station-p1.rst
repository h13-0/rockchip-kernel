.. SPDX-License-Identifier: GPL-2.0-only

======================================
Firefly ROC-RK3399-PC Plus (Station P1)
======================================

This board series is based on Rockchip develop-6.12 at
470f9dccbdc42e7b8a824d0a5c5640a10e9457d2. It reconstructs the changes
from board snapshots. The first two commits identify the Armbian patch
blobs. They are distribution patches, not mainline Linux releases.
Use the branch tip for hardware testing. Intermediate commits include
unconnected driver sources and intermediate fixes.

Build
=====

Use an AArch64 cross compiler (tested with GCC 13.3) and a separate
output directory per configuration. Run from the kernel source root::

  export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION=''
  out="$PWD/../out-p1"
  make O="$out" rockchip_linux_defconfig
  cfg=arch/arm64/configs
  scripts/kconfig/merge_config.sh -m -O "$out" "$out/.config" \
      "$cfg/rockchip_linux_docker.config" "$cfg/station_p1.config"
  make O="$out" olddefconfig
  make O="$out" -j6 rockchip/rk3399-roc-pc-plus.dtb
  wifi=drivers/net/wireless/rockchip_wlan/rkwifi/bcmdhd
  make O="$out" -j6 BCMDHD_ROOT="$wifi" Image modules
  make O="$out" BCMDHD_ROOT="$wifi" INSTALL_MOD_PATH="$out/stage" \
      INSTALL_MOD_STRIP=1 modules_install

For the debug build append arch/arm64/configs/station_p1_debug.config
to the merge command in a fresh output directory. The fragment changes
the kernel release. Use the matching modules and generate the initramfs
on the target system. Bootloader, firmware and MPP userspace are separate.

System sleep
============

Deep sleep requires the Rockchip RK3399 DDR v1.30 loader. The original
U-Boot TPL hangs during a suspend/resume cycle on this board. The tested
idbloader combines rk3399_ddr_800MHz_v1.30.bin with the original SPL.
Its SHA-256 over 262144 bytes starting at eMMC sector 64 is::

  d63b96142abb204384cc8443c25542b884b19f1f1fe53d1c7a53e68efd67af54

Keep mem_sleep_default=s2idle on the kernel command line until the
loader and wake sources have been verified. Select deep explicitly in
/sys/power/mem_sleep for testing, then write mem to /sys/power/state.
Check that the boot ID stays the same and the suspend count increases.

Use the HYM8563 (rtc0) for timekeeping only. It still provides xin32k.
Use the RK808 (rtc1) for all alarms, including short wakeups. Check that
rtc0 has no wakealarm file and that alarmtimer is attached to rtc1.
The RK808 calendar is unsynchronised. Set only relative alarms on rtc1.

IEP regression checks
=====================

Build the media selftests or compile rockchip_iep.c with the target
compiler. Pass the video node named rockchip-iep. Without an argument the
test skips. On the target, for example::

  dev=/dev/video0
  ./rockchip_iep "$dev"
  BT=1 ./rockchip_iep "$dev"
  HD=1 ./rockchip_iep "$dev"
  HD=1 BT=1 ./rockchip_iep "$dev"
  ./rockchip_iep "$dev" output
  ./rockchip_iep "$dev" capture
  ./rockchip_iep "$dev" release

Repeat the sequence and check kernel messages for atomic sleep, DMA,
IOMMU and reference warnings. The brightness check uses synthetic fields.
It does not validate all output pixels or inject a real bus stall.

Board checks
============

Check the GPU and MPP nodes, both CPU policies, the two L2 cache domains
and confirm that eMMC CQE is disabled by default. Check SDMMC pinmux
after boot and fbdev readback with HDMI connected. Compare kernel build
IDs and image digests across builds. CPU and GPU critical trips request
a reboot at 93 C. Hardware shutdown is set to 95 C. Panic triggers an
immediate reboot. Only the debug build enables thermal emulation.

The raw noise from ``/dev/hwrng`` is biased. Do not use it directly as
key material. Use ``/dev/random`` instead.

Do not use kexec from this 6.12 kernel series on Station P1. The board
becomes unresponsive after the kernel prints ``Bye!``, and the cause
is unknown.
