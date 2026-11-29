"""GPS configuration, lifecycle and the real serial NMEA adapter on a fake HAL."""
import importlib.machinery
import importlib.util
import json
import hashlib
import os
from pathlib import Path
import select
import shutil
import subprocess
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "rootfs/gps"
loader = importlib.machinery.SourceFileLoader("begonia_gps", str(SOURCE / "begonia-gps"))
spec = importlib.util.spec_from_loader(loader.name, loader)
gps = importlib.util.module_from_spec(spec)
loader.exec_module(gps)
epo_loader = importlib.machinery.SourceFileLoader("begonia_epo", str(SOURCE / "begonia-gps-epo"))
epo_spec = importlib.util.spec_from_loader(epo_loader.name, epo_loader)
epo = importlib.util.module_from_spec(epo_spec)
epo_loader.exec_module(epo)
record_loader = importlib.machinery.SourceFileLoader("begonia_record", str(SOURCE / "begonia-gps-record"))
record_spec = importlib.util.spec_from_loader(record_loader.name, record_loader)
recorder = importlib.util.module_from_spec(record_spec)
record_loader.exec_module(recorder)


class GpsRecordingTests(unittest.TestCase):
    def test_missing_or_partial_gps_state_does_not_stop_sampling(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "gps.json"
            self.assertIn("error", recorder.gps_state(path))
            path.write_text("{partial")
            self.assertIn("error", recorder.gps_state(path))
            value = {"payload": {"receiver": {"satellitesVisible": 6}}}
            path.write_text(json.dumps(value))
            self.assertEqual(recorder.gps_state(path), value)

    def test_recording_rotates_and_keeps_latest_complete_records(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            recording = recorder.Recording(path)
            try:
                recording.handler.maxBytes = 512
                recording.handler.backupCount = 2
                for index in range(50):
                    recording.write("gps", {"index": index})
                recording.status({"running": True})
            finally:
                recording.close()
            logs = list(path.glob("events.jsonl*"))
            self.assertEqual(len(logs), 3)
            self.assertTrue(all(p.stat().st_size <= 512 for p in logs))
            records = [json.loads(line) for p in logs for line in p.read_text().splitlines()]
            self.assertEqual(max(r["data"]["index"] for r in records), 49)
            self.assertGreater(min(r["data"]["index"] for r in records), 0)
            self.assertTrue(json.loads((path / "status.json").read_text())["running"])

    def test_expired_arming_does_not_start_journal_or_collect_location(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "armed-until").write_text(str(time.time() - 1))
            with patch.object(recorder, "snapshot") as snapshot, \
                    patch.object(recorder.subprocess, "Popen") as process:
                recorder.record(path, path / "gps.json", 60)
                snapshot.assert_not_called()
                process.assert_not_called()
            self.assertFalse((path / "events.jsonl").exists())


class GpsOrbitTests(unittest.TestCase):
    def setUp(self):
        self.start = 411048
        self.now = epo.GPS_EPOCH + self.start * 3600 + 12 * 3600
        self.data = b"".join((self.start + epoch * 6).to_bytes(3, "little") + bytes([sv]) + bytes(68)
                             for epoch in range(12) for sv in epo.SATELLITES)
        self.metadata = hashlib.md5(self.data).hexdigest().encode() + b" \0 \0\n"

    def test_orbits_must_be_complete_current_and_have_expected_satellite_records(self):
        self.assertGreater(epo.valid_until(self.data, self.now), self.now)
        for data, now in [(self.data[:-1], self.now), (self.data, self.now + 72 * 3600),
                          (self.data, self.now - 24 * 3600),
                          (self.data[:3] + b"\xff" + self.data[4:], self.now)]:
            with self.subTest(now=now, length=len(data)), self.assertRaises(ValueError):
                epo.valid_until(data, now)

    def test_failed_or_corrupt_download_preserves_existing_cache(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "EPOHAL.DAT").write_bytes(b"old cache")
            for results in ([OSError("offline"), OSError("offline")],
                            [self.metadata, b"corrupt", self.metadata, b"corrupt"]):
                with patch.object(epo, "fetch", side_effect=results), self.assertRaises(RuntimeError):
                    epo.update(path, self.now)
                self.assertEqual((path / "EPOHAL.DAT").read_bytes(), b"old cache")

    def test_fallback_download_is_validated_and_fresh_cache_avoids_network(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            with patch.object(epo, "fetch", side_effect=[OSError("offline"), self.metadata, self.data]):
                epo.update(path, self.now)
            self.assertEqual((path / "EPOHAL.DAT").read_bytes(), self.data)
            self.assertEqual((path / "EPO.DAT").read_bytes(), self.data)
            self.assertEqual(list(path.glob(".epo-*")), [])
            os.utime(path / "EPOHAL.DAT", (self.now, self.now))
            with patch.object(epo, "fetch") as fetch:
                epo.update(path, self.now + 3600)
                fetch.assert_not_called()


class GpsInstallTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name)
        self.root = self.path / "root"
        (self.root / "usr").mkdir(parents=True)
        self.config = self.root / "home/alarm/.config/LIVI/config.json"
        self.config.parent.mkdir(parents=True)
        self.bin = self.path / "bin"
        self.bin.mkdir()
        chroot = self.bin / "chroot"
        chroot.write_text('''#!/usr/bin/env python3
import os, sys
if sys.argv[2:4] == ["getent", "passwd"]:
    print(f"alarm:x:{os.getuid() or 1000}:{os.getgid()}:alarm:/home/alarm:/bin/bash")
if any(a in ("start", "restart", "--now") for a in sys.argv):
    sys.exit("offline installer tried to start services")
''')
        chroot.chmod(0o755)
        self.adapters = self.path / "adapters"
        self.adapters.mkdir()
        for name in ("begonia-gps-nmea", "begonia-gps-properties32.so", "begonia-gps-properties64.so"):
            (self.adapters / name).write_text("build fixture")

    def install(self):
        return subprocess.run(["bash", str(REPO / "rootfs/install-gps.sh"),
                               str(self.root), "alarm", str(self.adapters)],
                              env=dict(os.environ, PATH=f"{self.bin}:{os.environ['PATH']}"),
                              capture_output=True, text=True, timeout=10)

    def test_offline_install_preserves_settings_off_choice_and_original_backup(self):
        original = {"gpsEnabled": False, "gpsDevice": "/dev/ttyAMA0",
                    "country": "ES", "wifiPassword": "keep-me", "touchCalibration": [1, 0, 0]}
        self.config.write_text(json.dumps(original))
        for _ in range(2):
            result = self.install()
            self.assertEqual(result.returncode, 0, result.stderr)
        config = json.loads(self.config.read_text())
        self.assertFalse(config["gpsEnabled"])
        self.assertEqual(config["gpsDevice"], "/run/begonia-gps/nmea")
        self.assertEqual(config["wifiPassword"], original["wifiPassword"])
        self.assertEqual(config["touchCalibration"], original["touchCalibration"])
        backup = self.config.with_name("config.before-begonia-gps.json")
        self.assertEqual(json.loads(backup.read_text()), original)
        self.assertEqual(backup.stat().st_mode & 0o777, 0o600)
        unit = (self.root / "etc/systemd/system/begonia-gps.service").read_text()
        self.assertIn("PrivateMounts=yes", unit)
        self.assertNotIn("__", unit)

    def test_new_configuration_enables_internal_receiver(self):
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(self.config.read_text()), {
            "gpsEnabled": True, "gpsDevice": "/run/begonia-gps/nmea", "gpsBaudRate": 38400})

    def test_invalid_config_is_preserved_without_installing_service(self):
        self.config.write_text("broken config")
        result = self.install()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.config.read_text(), "broken config")
        self.assertFalse((self.root / "etc/systemd/system/begonia-gps.service").exists())


class GpsSupervisorTests(unittest.TestCase):
    def test_receiver_only_runs_for_explicit_internal_gps_selection(self):
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / "config.json"
            for value, expected in [({}, False),
                                    ({"gpsEnabled": True, "gpsDevice": "/dev/ttyUSB0"}, False),
                                    ({"gpsEnabled": False, "gpsDevice": "/run/begonia-gps/nmea"}, False),
                                    ({"gpsEnabled": "true", "gpsDevice": "/run/begonia-gps/nmea"}, False),
                                    ({"gpsEnabled": True, "gpsDevice": "/run/begonia-gps/nmea"}, True)]:
                config.write_text(json.dumps(value))
                self.assertEqual(gps.enabled(config), expected)
            config.write_text("incomplete write")
            self.assertFalse(gps.enabled(config))

    def test_toggle_off_and_shutdown_stop_client_before_engine(self):
        events = []
        daemon = Mock(name="daemon")
        client = Mock(name="client")
        daemon.poll.return_value = client.poll.return_value = None
        gps.stopping = False
        self.addCleanup(setattr, gps, "stopping", False)

        def tick(_seconds):
            if len(events) >= 2:
                gps.stopping = True

        with patch.object(gps, "enabled", side_effect=[True, True, False]), \
                patch.object(gps, "hal_ready", return_value=True), \
                patch.object(gps, "start_android", side_effect=[daemon, client]), \
                patch.object(gps, "stop", side_effect=lambda p: events.append(p) if p else None), \
                patch.object(gps.time, "sleep", side_effect=tick), \
                patch.object(gps, "OUTPUT", Path("/tmp/nonexistent-begonia-gps-test")):
            gps.serve(Path("unused"))
        self.assertEqual(events, [client, daemon])


@unittest.skipUnless(shutil.which("cc"), "native C compiler required for the fake HAL")
class GpsNmeaTests(unittest.TestCase):
    def test_time_assistance_requires_sync_and_pairs_utc_with_boottime(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            source = directory / "time-test.c"
            source.write_text(r'''
#define _GNU_SOURCE
#include <assert.h>
#include <sys/timex.h>
#include <time.h>
static int flags, clock_state, boottime_reads, calls;
static int query_time(struct timex *state) {
    state->status = flags;
    state->maxerror = 123456;
    return clock_state;
}
static int read_clock(clockid_t clock, struct timespec *out) {
    if (clock == CLOCK_REALTIME) {
        *out = (struct timespec){2000000000, 123000000};
    } else {
        assert(clock == CLOCK_BOOTTIME);
        *out = (struct timespec){100, boottime_reads++ ? 2500000 : 0};
    }
    return 0;
}
#define adjtimex query_time
#define clock_gettime read_clock
#define main adapter_main
#include "begonia-gps-nmea.c"
#undef main
static int inject(int64_t utc, int64_t reference, int uncertainty) {
    assert(utc == 2000000000123LL);
    assert(reference == 100000);
    assert(uncertainty == 127);
    calls++;
    return 0;
}
int main(void) {
    struct gps_interface iface = {.inject_time = inject};
    flags = STA_UNSYNC;
    assert(inject_system_time(&iface) != 0 && calls == 0);
    flags = 0;
    clock_state = TIME_ERROR;
    assert(inject_system_time(&iface) != 0 && calls == 0);
    clock_state = -1;
    assert(inject_system_time(&iface) != 0 && calls == 0);
    clock_state = TIME_OK;
    assert(inject_system_time(&iface) == 0 && calls == 1);
    iface.inject_time = NULL;
    assert(inject_system_time(&iface) != 0 && calls == 1);
    atomic_store(&time_requested, 0);
    callbacks.request_time();
    assert(atomic_load(&time_requested));
    return 0;
}
''')
            binary = directory / "time-test"
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-I", str(SOURCE),
                            str(source), "-ldl", "-pthread", "-o", str(binary)],
                           check=True, capture_output=True)
            subprocess.run([str(binary)], check=True, capture_output=True, timeout=5)

    def test_nmea_crosses_a_real_pty_and_link_is_removed_on_stop(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            fake = directory / "fake.c"
            fake.write_text(r'''
#include "android-gps-abi.h"
#include <string.h>
#include <unistd.h>
static struct gps_callbacks *cb;
static volatile int running;
static void *send_nmea(void *unused) {
    (void)unused;
    while (running) {
        const char *s = "$GPGGA,123519.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*69\r\n";
        cb->nmea(0, s, strlen(s));
        usleep(50000);
    }
    return 0;
}
static int init(struct gps_callbacks *c) { cb=c; return c->size == 112 ? 0 : -1; }
static int start(void) { pthread_t t; running=1; return pthread_create(&t, 0, send_nmea, 0); }
static int stop(void) { running=0; return 0; }
static void cleanup(void) { }
static int mode(int a,int b,uint32_t c,uint32_t d,uint32_t e) { return 0; }
static const struct gps_interface iface = {
    .size=sizeof(iface), .init=init, .start=start, .stop=stop, .cleanup=cleanup,
    .set_position_mode=mode
};
static const struct gps_interface *get(struct gps_device *d) { return &iface; }
static struct gps_device device = {.get_gps_interface=get};
static int open_gps(const struct gps_hw_module *m, const char *s, struct gps_hw_device **d) {
    *d=(struct gps_hw_device *)&device; return 0;
}
static struct gps_hw_methods methods = {.open=open_gps};
struct gps_hw_module HMI = {.methods=&methods};
''')
            library = directory / "fake.so"
            binary = directory / "adapter"
            subprocess.run(["cc", "-shared", "-fPIC", "-I", str(SOURCE), str(fake),
                            "-pthread", "-o", str(library)], check=True, capture_output=True)
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(SOURCE / "begonia-gps-nmea.c"),
                            "-ldl", "-pthread", "-o", str(binary)], check=True, capture_output=True)
            link = directory / "nmea"
            process = subprocess.Popen([str(binary), str(link)], stdout=subprocess.DEVNULL,
                                       stderr=subprocess.PIPE,
                                       env=dict(os.environ, BEGONIA_GPS_HAL=str(library)))
            try:
                deadline = time.monotonic() + 5
                while not link.exists() and process.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.02)
                self.assertTrue(link.exists(), process.poll())
                fd = os.open(link, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                try:
                    self.assertTrue(select.select([fd], [], [], 2)[0])
                    self.assertIn(b"$GPGGA,", os.read(fd, 4096))
                    os.write(fd, b"\xb5\x62\x0a\x04\x00\x00\x0e\x34")
                finally:
                    os.close(fd)
            finally:
                process.terminate()
                _, error = process.communicate(timeout=5)
            self.assertEqual(process.returncode, 0, error.decode())
            self.assertFalse(link.is_symlink())


if __name__ == "__main__":
    unittest.main()
