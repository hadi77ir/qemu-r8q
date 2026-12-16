Samsung Galaxy S20 FE 5G (``r8q``)
==================================

The ``r8q`` machine models the Samsung Galaxy S20 FE 5G
(SM-G781B) built around the Qualcomm SM8250 (kona, Snapdragon
865) SoC.  It is a development target for mainline-kernel and
Droidius work: the CPUs, GICv3, architected timer and UFS host
controller are functional, while most other SoC blocks are
stubs that log accesses (``-d unimp``) instead of aborting, so
a kernel can be brought up block by block.  The verified
memory map and the full stock boot-chain research live in
``r8q-design-notes.md`` next to this file.

Implemented devices
-------------------

 * 8 CPUs: 4x Cortex-A55 (Kryo 585 Silver) + 4x Cortex-A77
   (Kryo 585 Gold/Prime), MPIDR Aff1 = core index.  This QEMU
   has no ``cortex-a77`` model yet, so the big cores fall back
   to ``cortex-a76`` with a warning at startup; ID registers
   therefore differ from real Kryo 585 silicon.  ``-smp`` with
   fewer than 8 CPUs instantiates a prefix of the topology.
   ``-cpu`` is ignored.
 * DRAM at ``0x80000000``, 8 GiB by default (the SM-G781B SKU);
   smaller sizes down to 128 MiB are accepted with ``-m``.
 * GICv3: distributor ``0x17a00000``, redistributors
   ``0x17a60000`` (8 frames), SPIs up to the architectural
   maximum so DT-referenced lines exist even for stub blocks.
 * Architected timer at 19.2 MHz.
 * UFS host controller (``sysbus-ufs``, id ``ufs0``) at
   ``0x1d84000``, SPI ``0x109`` -- the boot device.  Attach
   LUNs with ``-device ufs-lu,bus=ufs0,...``.
 * QEMU-only development transports in a gap of the SM8250
   map (DISPCC ends at ``0x0af20000``, the PDC starts at
   ``0x0b220000``; nothing on real hardware lives here):
   8 virtio-mmio slots at ``0x0b100000`` + ``n * 0x1000``,
   SPIs ``0x300``-``0x307``, and a PL011 UART at
   ``0x0b108000``, SPI ``0x308``, wired to ``-serial``.
   A development DT must describe these nodes explicitly; a
   production r8q DT must not.
 * Unimplemented-device stubs for the major SM8250 blocks at
   their DTB-verified addresses, including GCC (``0x100000``),
   TLMM (``0x0f000000``), SPMI arbiter and windows
   (``0x0c440000``...), RPMh RSC (``0x18200000``), IMEM
   (``0x146bf000``), DWC3 USB (``0x0a600000``/``0x0a800000``),
   MDSS/DSI (``0x0ae00000``), PCIe controllers/PHYs and config
   windows, apps SMMU (``0x15000000``), GENI UART
   (``0x988000``, the hardware console -- not modelled yet),
   UFS PHY/ICE, watchdog and QFPROM.

Boot chain status
-----------------

The stock chain (PBL -> XBL -> TZ/HYP -> EDK2/ABL ->
kernel) is **stubbed, not executed**.  The machine mimics
the ABL -> kernel handover directly:

 * ``-kernel`` Image is loaded at DRAM + ``0x80000``,
   ``-dtb`` is loaded and passed in ``x0``, ``-initrd`` and
   ``-append`` are conveyed through the DTB ``/chosen`` node.
 * Entry is at Non-secure EL1 on core 0.  There is no guest
   EL3 and (by default) no EL2: QEMU's PSCI SMC emulation
   stands in for PBL/TZ, so the kernel releases secondary
   cores with the usual PSCI ``CPU_ON`` SMCs, matching the
   ``arm,psci-1.0`` / ``method = "smc"`` DT description.
 * ``-machine r8q,guest-el2=on`` exposes EL2 and boots at
   EL2 instead (KVM / EDK2-at-EL2 experiments).
 * Strict validation (``contrib/r8q/STRICT-VALIDATION.md``):
   ``-machine r8q,strict-validation=off|warn|assert`` (default
   ``warn``: peripheral contract violations are logged with the
   guest PC and counted, guest-visible behaviour is unchanged,
   so stock boot is unaffected; ``assert`` stops on S2+
   violations).  Counters are readable via HMP
   ``info r8q-strict`` or the ``strict-validation-summary`` QOM
   property; ``strict-validation-inject=<peripheral>:<point>
   [:<count>]`` arms error injection (e.g. ``ufs:is-error:1``,
   ``gcc:pll-nolock:1``) and
   ``strict-validation-poll-limit=<n>`` bounds poll-spin
   detection.  Wired today: UFS host controller, SPMI
   arbiter/APID/EE and GCC ACK stubs.

Where the chain stops today: no PBL/XBL/TZ/HYP binaries run,
there is no AVB/vbmeta verification, no fastboot gadget, no
RPMh clock/regulator arbitration (the RSC is a logging stub,
so votes neither complete nor fail -- drivers must tolerate
or be patched around it), no SCM/QSEECom, and no PIL
remoteproc loading.  Entering EDK2/ABL as a ``-kernel``
payload at EL1 is the intended next step; it will need the
GENI UART, RPMh, SPMI/PMIC and DWC3 gadget surfaces first.

Console: the hardware GENI UART is a stub, so use the
QEMU-only PL011 (``earlycon=pl011,mmio32,0x0b108000
console=ttyAMA0`` with a matching DT node) or a virtio
console (``console=hvc0``).  For display, the ABL splash
framebuffer carveout at ``0x9c000000`` (``0x2300000`` bytes)
is scanned out by the peripheral model (below), so a
``simple-framebuffer`` DT node pointing there (1080x2400)
shows up in the QEMU window.

Peripherals
-----------

Board peripherals live in ``hw/arm/r8q-peripherals.c``
(interface in ``include/hw/arm/r8q-peripherals.h``).  Parts
whose real interface is I2C/SPI/PCIe firmware get an invented,
documented MMIO bring-up harness in the free window at
``0x70000000`` with a functional core (touch input, PCM
playback, synthetic camera frames); those register maps are
**not** hardware-accurate and no stock driver will talk to
them.  Everything else is a truthful logging stub.  Status:

.. list-table::
   :header-rows: 1

   * - Peripheral
     - Part / path
     - Status
   * - Display
     - S6E3FC3 AMOLED via MDSS/DSI ``0x0ae00000``, splash FB ``0x9c000000``
     - MDSS logging stub + harness regs; splash FB scanned out to QEMU window
   * - Touch
     - FTS5CU56A (I2C/SPI)
     - functional harness core (pointer input) at ``0x70000000``, SPI 0xd0 placeholder
   * - Audio
     - CS35L41 amp + WCD938x codec (SoundWire/SLIMbus)
     - functional harness core (PCM ring -> QEMU audio) at ``0x70010000``; no LPASS model
   * - Cameras
     - IMX616 / S5K3L6 / IMX555 / HI847 via CSI/CAMSS
     - functional harness core (synthetic frames) at ``0x70020000``; CAMSS not modelled
   * - Wi-Fi / Bluetooth
     - QCA6390 over PCIe
     - PCIe stub; use virtio-net for development
   * - Modem
     - SDX55 over PCIe/MHI
     - PCIe/IPA stubs; no MHI model
   * - Charger / fuel gauge
     - MAX77705 (I2C), PMICs behind SPMI
     - SPMI stub; harness stub at ``0x70030000`` (87%, 4120 mV)
   * - Fingerprint
     - GW9558 (SPI)
     - harness stub at ``0x70040000`` (not enrolled)
   * - NFC
     - SN100U (I2C/SPI)
     - harness stub at ``0x70050000`` (no field)
   * - Sensors
     - SLPI remoteproc (PIL/SMEM/GLINK)
     - IPCC stub; harness stub at ``0x70060000`` (static accel/light); no PIL/SMEM yet
   * - USB
     - DWC3 ``0x0a600000``
     - stub; no host or gadget function yet
   * - microSD
     - SDHCI ``0x08804000``
     - stub

Running
-------

Mainline kernel with a development DT (PL011 + virtio nodes
added, root on UFS), 4 GiB to fit a small host:

.. code-block:: shell

  $ qemu-system-aarch64 -M r8q -m 4G -smp 8 \
      -kernel Image -dtb sm8250-r8q-dev.dtb \
      -append "earlycon=pl011,mmio32,0x0b108000 console=ttyAMA0 root=/dev/sda2 rw" \
      -drive file=rootfs.img,format=raw,if=none,id=ufsroot \
      -device ufs-lu,bus=ufs0,drive=ufsroot,lun=0 \
      -serial mon:stdio -display none -d unimp

Multiple LUNs (e.g. a GPT user LUN plus boot LUNs) attach the
same way, one ``-device ufs-lu,bus=ufs0,lun=N`` per LUN.
For a virtio console/block fallback instead of UFS root, add
e.g. ``-device virtio-serial-device -device virtconsole,chardev=...``
and ``-device virtio-blk-device,drive=...``; they land on the
virtio-mmio slots described above.

Note the default 8 GiB of guest RAM needs a host that can
back it; use ``-m 2G``/``-m 4G`` on smaller machines (the
splash framebuffer carveout needs ``-m`` above ~512 MiB).
