# MT6785 hardware video decoding

The begonia DTB now describes the VDEC register windows, interrupt, clock,
power domain and twelve IOMMU ports on SMI LARB2. The register windows and
interrupt come from Xiaomi's begonia-r-oss kernel. The clock, power and IOMMU
references use the existing postmarketOS MT6785 providers.
[Xiaomi MT6785 device tree](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/arch/arm64/boot/dts/mediatek/mt6785.dts#L3414-L3445)
· [Xiaomi VDEC port assignments](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/arch/arm64/boot/dts/mediatek/mt6785.dts#L922-L934)

Workflows 02 and 04 build the mainline MediaTek V4L2 codec modules and the
begonia VCU startup module through `boot/configure-kernel.sh`. The MT6785
decoder node is disabled pending frame decode support. LIVI currently decodes
projection video through GStreamer's software decoders.

## VCU transport

Xiaomi's MT6785 decoder sends commands and receives replies through a VCU
character device opened by the Android `vpud` service. The vendor driver also
handles shared buffers and GCE command submission for that service. The
mainline MediaTek codec driver uses SCP remoteproc or the older VPU interface.
The MT6785 port needs a compatible VCU backend and decoder protocol before it
can register a working V4L2 decoder.
[Xiaomi VCU transport](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/drivers/media/platform/mtk-vcu/mtk_vcu.c)
· [Mainline codec firmware interface](https://github.com/torvalds/linux/blob/v6.16/drivers/media/platform/mediatek/vcodec/common/mtk_vcodec_fw.c)

MediaTek's Genio Linux 6.6 VCU source provides a reference for the kernel
port. The MT8167 version uses a 48-byte message payload and ioctl number 4
for receiving commands. Xiaomi's MT6785 uses a 72-byte payload, ioctl number
10 and separate GCE submission and completion ioctls. A backend for the
stock begonia daemon needs to match the Xiaomi interface.
[Genio MT8167 VCU ABI](https://gitlab.com/mediatek/aiot/bsp/mtk-vcu-driver/-/blob/82cb21d24b7154956eaac4f4992bea73d911d9ea/external_include/uapi/linux/mtk_vcu_controls.h)
· [Xiaomi MT6785 VCU ABI](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/include/uapi/linux/mtk_vcu_controls.h)

The begonia Android 11 `vpud` binary is 32-bit ARM and uses Android's
`/system/bin/linker`. It links to `libvpud_vcodec.so` and `libion.so`, among
other Android libraries. The startup test uses the Android runtime and vendor
libraries from the two stock partitions, which it mounts read-only.
[Begonia vendor binary](https://github.com/begonia-dev/android_vendor_redmi_begonia/blob/f5bde3900b9b5775f296176c5f59dc85b45344f8/proprietary/vendor/bin/vpud)

## Startup and format query on begonia

`begonia-vcu` implements the startup handshake and the decoder format query.
The module only loads on begonia and supports a single daemon session.
The query reads the format table from the session's shared buffer. It checks
the reply and bounds before reading the table.

On the development handset with kernel `6.16.4-begonia-wifi`, the stock
daemon reported VCU version `0.2.14`, decoder capabilities `0x00000010` and
encoder capabilities `0x00000000`. Its format table included `H264` and
`H265` in two consecutive runs. The daemon printed chip-name and real-time
scheduling warnings and needed forced termination after the test. The module
unloaded, its mounts were removed, and LIVI stayed active with zero restarts.

To repeat this check with a module built for the running kernel:

```bash
sudo insmod ./begonia-vcu.ko
sudo bash scripts/test-vcu-startup.sh
sudo rmmod begonia_vcu
```

The test uses private mount and PID namespaces and stops the daemon when it
finishes. Set `VCU_TRACE` to a writable absolute path in the test's environment
to capture an optional `strace`.

## Decoder instance requests

The VCU transport can send the H.264 and H.265 init and deinit messages. Codec
workers in the same Android process can open their own VCU file descriptors.
The test checks the reply command, channel, cookie and shared-memory address.
Closing the control connection detaches the workers and cancels a pending
request.

Set `VCU_TEST_DECODERS=1` in the startup test's environment to try both codec
instances after the format query. On the Xiaomi, both requests reached the
stock daemon and its codec worker opened an additional `/dev/vcu` descriptor.
Instance creation failed in `eVideoMemAlloc`. The vendor worker tried to open
`/dev/ion`, which the current Linux kernel does not provide. The decoder still
needs compatible DMA buffer allocation and mapping, GCE submission and a
V4L2 frame queue.

## Handset acceptance

After the backend is available, identify the VDEC node with `v4l2-ctl --list-devices`.
Use `v4l2-ctl -d /dev/videoN --all --list-formats-out --list-formats` to confirm
that the decoder advertises the compressed input and raw capture formats.
For a request-based decoder, also verify the matching media controller and its
topology with `media-ctl`.

Use LIVI's bundled GStreamer runtime as the kiosk user to confirm each factory
registers and produces frames from known H.264 and H.265 streams. LIVI 10.5.0
tries `v4l2slh264dec` and `v4l2slh265dec` for stateless V4L2, and
`v4l2h264dec` and `v4l2h265dec` for stateful V4L2.
[LIVI 10.5.0 decoder selection](https://github.com/f-io/LIVI/blob/748ec9420b719e5949b0d36a78d3f812738612e5/native/crates/livi-video/src/codec.rs#L67-L84)

```bash
bash scripts/test-livi-hw-decoder.sh "$livi_gstreamer_dir" h264 sample.264
bash scripts/test-livi-hw-decoder.sh "$livi_gstreamer_dir" h265 sample.265
```

Use the AppImage's `resources/gstreamer/linux-arm64` directory and raw Annex B
elementary streams. The test passes when a V4L2 pipeline returns decoded buffers.
On the running Xiaomi, LIVI's bundle registered no V4L2 decoder factory for
either codec. Its software decoders each produced all five test frames.

Then run an Android Auto session and check `journalctl -u livi-kiosk -b` for the
actual decoder selected and the first decoded frame. Compare CPU use and dropped
frames against software decoding with the same stream and projection settings.
