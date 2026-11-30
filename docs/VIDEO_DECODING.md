# MT6785 hardware video decoding

The begonia DTB now describes the VDEC register windows, interrupt, clock,
power domain and twelve IOMMU ports on SMI LARB2. The register windows and
interrupt come from Xiaomi's begonia-r-oss kernel. The clock, power and IOMMU
references use the existing postmarketOS MT6785 providers.
[Xiaomi MT6785 device tree](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/arch/arm64/boot/dts/mediatek/mt6785.dts#L3414-L3445)
· [Xiaomi VDEC port assignments](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/arch/arm64/boot/dts/mediatek/mt6785.dts#L922-L934)

Workflows 02 and 04 build the mainline MediaTek V4L2 modules and
`begonia-vcu`, `begonia-ion` and `begonia-video` through
`boot/configure-kernel.sh`. The MT6785 decoder node supplies the IOMMU
ports for work and capture buffers. LIVI currently decodes projection
video through GStreamer's software decoders on the development handset's
earlier boot image.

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
Before the allocator was added, instance creation failed in `eVideoMemAlloc`
after the vendor worker tried to open `/dev/ion`.

## VDEC work-buffer allocator

The stock 32-bit library calls `mt_ion_open`, which sets the client name.
The normal `eVideoMemAlloc` path then calls `ion_alloc_camera` for heap bit 12,
shares the handle as an fd, and maps that fd into the daemon. On the bitstream
path, the daemon imports a DMA-buf fd supplied by the kernel and looks up its
IOVA through the imported handle. It uses
MediaTek's multimedia `GET_IOVA` command (group 1, operation 8) with legacy
VDEC port 23. Teardown unmaps the CPU address, closes the fd and frees the
handle. The library also has per-buffer cache clean, invalidate and flush
calls. [Android libion ABI](https://android.googlesource.com/platform/system/memory/libion/+/master/ion.c)
· [Xiaomi compat ION ABI](https://raw.githubusercontent.com/MiCode/Xiaomi_Kernel_OpenSource/777ef5dfc3c93ae5e8f004bec4285230295760b5/drivers/staging/android/ion/compat_ion.c)
· [Xiaomi MT6785 port numbering](https://raw.githubusercontent.com/MiCode/Xiaomi_Kernel_OpenSource/777ef5dfc3c93ae5e8f004bec4285230295760b5/drivers/misc/mediatek/m4u/mt6785/m4u_port.h)

`begonia-ion` binds to the enabled VDEC device and exports zeroed DMA-bufs
with contiguous 32-bit IOVAs in its IOMMU domain. The last handle, fd or
userspace mapping to go away releases the DMA-buf and the IOMMU mapping.
The startup test gives the stock daemon access to the root-only device inside
its private `/dev`.

Boot with the updated begonia DTB and use modules built for that kernel.

```bash
sudo insmod ./begonia-vcu.ko
sudo insmod ./begonia-ion.ko
sudo env VCU_H264_CYCLES=10 bash scripts/test-vcu-startup.sh
sudo rmmod begonia_ion begonia_vcu
```

Each cycle must return successful H.264 init and deinit replies, allocate at
least one DMA-buf, retrieve an IOVA, and return to zero live buffers and
bytes while the daemon is still running. The four fields in
`/sys/class/misc/ion/buffer_stats` are live buffers, live bytes, cumulative
allocations and cumulative IOVA queries.

## H.264 frame bring-up

The stock Android 11 daemon completed ten H.264 init/deinit cycles in an
ARM64 QEMU guest with an emulated SMMU and on the Xiaomi with its physical
VDEC IOMMU. Each handset cycle ended with zero live buffers and bytes.

A separate `DEC_START` probe submitted the first access unit of a 128×96
H.264 clip on a DMA-buf. The stock decoder called `ION_IOC_IMPORT`, retrieved
the IOVA, and requested a shared mapping of the VDEC register window at
`0x16000000` with length `0x40000`. `begonia-vcu` now supports that mapping
for the decoder session and holds the VDEC power domain and clock while the
mapping exists. The register mapping succeeded in the guest, and
`DEC_START` completed on the Xiaomi. [Xiaomi VCU buffer and register ABI](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/777ef5dfc3c93ae5e8f004bec4285230295760b5/drivers/media/platform/mtk-vcu/mtk_vcu.c)

The handset returned `MM21` with two logical planes. The stock decoder writes
the planes into a contiguous IOVA span. The driver synchronizes the encoded
input for the device and acknowledges VDEC completion. CAPTURE defaults to
linear NV12 with two exportable V4L2 planes, which the driver fills by
untiling the hardware output on the CPU. Clients can also request tiled MM21.
Firmware references keep the original DMA surfaces live until release or
stream teardown.
[Linux MM21 layout](https://docs.kernel.org/6.16/userspace-api/media/v4l/pixfmt-yuv-planar.html)

On the Xiaomi, six consecutive runs through `/dev/videoN` each decoded all
five 128×96 frames in the test clip. Every frame matched the I420 reference
byte for byte. All 60 H.264 init/deinit cycles and all six V4L2 stream
teardowns ended with zero live DMA buffers and zero allocated bytes. The
final run also checked the allocator with `vpud` still running after the
V4L2 client closed. The handset tests used a temporary VDEC platform device
on the running kernel.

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

The driver announces the size reported by `vpud` through
`V4L2_EVENT_SOURCE_CHANGE`. A resolution change ends the old CAPTURE queue
with `V4L2_BUF_FLAG_LAST`. `V4L2_DEC_CMD_STOP` drains pictures held in the
firmware and signals end of stream.
[V4L2 stateful decoder interface](https://docs.kernel.org/6.16/userspace-api/media/v4l/dev-decoder.html)

On the Xiaomi, LIVI 10.5.0's bundled GStreamer 1.28.9 selected
`v4l2h264dec` as the kiosk user. The 128×96 fixture, a 320×240 stream with
B-frames, and a stream changing from 320×240 to 128×96 matched the I420
references byte for byte and reached end of stream. The bundled
`waylandsink` accepted all five 1280×720 frames directly as NV12 DMA-bufs on
LIVI's running compositor. The allocator returned to zero live buffers
while `vpud` was still running.

A live Android Auto session negotiated NV12 DMA-bufs and left the panel
black. The Begonia kiosk sets `LIVI_GST_SINK` to convert system-memory NV12
to BGRx before `waylandsink`. The panel showed the Android Auto picture
with this setting and LIVI continued using `v4l2h264dec` for H.264.

The image installer enables `begonia-vpud.service` as a dependency of the
LIVI kiosk. On a boot with the VDEC device tree node and the stock Android
partitions present, the service starts `vpud` and registers the video
device after the daemon reports H.264. Check both services before testing
projection on the updated image.

```bash
systemctl status begonia-vpud.service livi-kiosk.service
v4l2-ctl --list-devices
```

Use FFmpeg and libx264 on a host to generate the aligned five-frame H.264 clip
and the software reference for the byte-for-byte check.

```bash
ffmpeg -f lavfi -i testsrc2=size=128x96:rate=5 -frames:v 5 \
    -c:v libx264 -profile:v baseline -threads 1 -pix_fmt yuv420p \
    -x264-params keyint=5:min-keyint=5:scenecut=0:aud=1:repeat-headers=1 \
    -f h264 known.264
ffmpeg -i known.264 -pix_fmt yuv420p -f rawvideo known.i420
```

For the isolated direct V4L2 check, stop `begonia-vpud.service` first. Use
the updated DTB and modules built for that kernel. Select the `begonia-vdec`
device shown by `v4l2-ctl --list-devices`.

```bash
sudo modprobe begonia-video
sudo env VCU_H264_CYCLES=10 bash scripts/test-vcu-startup.sh \
    python3 scripts/test-v4l2-h264.py /dev/videoN known.264 known.i420
cat /sys/class/misc/ion/buffer_stats
```

The direct test queues one Annex B access unit per OUTPUT buffer, untiles the
returned MM21 CAPTURE planes into I420, and compares each frame in display
order. It explicitly sets the capture dimensions and asks for MM21 to test
the native tiled output path.

The same reference can be passed as the fourth argument to
`test-livi-hw-decoder.sh` to require the bundled GStreamer decoder's entire
I420 output to match.

Then run an Android Auto session and check `journalctl -u livi-kiosk -b` for the
actual decoder selected and the first decoded frame. Compare CPU use and dropped
frames against software decoding with the same stream and projection settings.
