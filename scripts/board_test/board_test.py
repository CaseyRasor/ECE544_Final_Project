"""Board test of final_application: every feature, with nobody at the board.

The app takes test commands on its console UART (sw/apps/final_app/console_task.c,
test_command()): "@sw XXXX" sets the switches it reads, "@btn C" presses a
button, "@state" reports the mode, fps, CNN, stream and viewer state.  This
script drives those, sends photos and browser video through the cloud relay
exactly as the web page does (relay.mjs, which uses the page's own client),
watches the board camera as website viewers, and checks the answers, the
console and the state after every step.  At the end the switches are given
back to the board ("@sw -").

Needs: the board running final_application (from flash or JTAG; --load loads
final_application/build/final_application.elf over JTAG first), the ESP32
uploader online at the relay, the OV5640 camera, node (with the uploader's
web/node_modules installed), Python 3 with pyserial (or PlatformIO's copy of
it) and Pillow.

  python scripts/board_test/board_test.py                 all tests
  python scripts/board_test/board_test.py --only camera   tests whose name contains "camera"
  python scripts/board_test/board_test.py --list          the test names

The relay host comes from PlatformIO/ESP32-image-uploader/include/secrets.h
(CLOUD_URL) and is not printed.  The console log goes to board_test_console.log
next to this script, with a summary at the end of the run.
"""
import argparse
import json
import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
UPLOADER = ROOT / 'PlatformIO' / 'ESP32-image-uploader'
IMAGES = ROOT / 'PlatformIO' / 'ESP32_bridge' / 'images' / 'preview'
LABELS = ['bird', 'cat', 'dog', 'horse']

try:
    import serial  # noqa: E402
except ImportError:  # PlatformIO's Python environment has pyserial
    sys.path.append(str(Path.home() / '.platformio' / 'penv' / 'Lib' / 'site-packages'))
    import serial  # noqa: E402
from PIL import Image  # noqa: E402


# ----------------------------------------------------------------------------- FPGA console

class Fpga:
    """The app's console: a reader thread keeps every line; commands wait for their '@' answer."""

    def __init__(self, port, log_path):
        self.ser = serial.Serial(port, 115200, timeout=0.05)
        self.lines = []                 # (time, text)
        self.lock = threading.Lock()
        self.log = open(log_path, 'w', encoding='utf-8', newline='\n')
        self.stop = False
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        buf = b''
        while not self.stop:
            try:
                buf += self.ser.read(4096)
            except serial.SerialException:
                time.sleep(0.1)
                continue
            while b'\n' in buf:
                raw, buf = buf.split(b'\n', 1)
                text = raw.decode(errors='replace').rstrip('\r')
                with self.lock:
                    self.lines.append((time.time(), text))
                self.log.write(text + '\n')
                self.log.flush()

    def mark(self):
        with self.lock:
            return len(self.lines)

    def since(self, mark):
        with self.lock:
            return [t for _, t in self.lines[mark:]]

    def note(self, text):
        self.log.write(f'#### {text}\n')
        self.log.flush()

    def wait_line(self, pattern, mark, timeout):
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            for line in self.since(mark):
                if rx.search(line):
                    return line
            time.sleep(0.05)
        return None

    def cmd(self, text, answer, timeout=2.0, tries=4):
        """Send '@text'; return the first answer line starting with `answer`.  The
        UART Lite holds 16 characters and the app reads them between steps, so a
        command sent during a long step can be lost (the app then answers "@err
        lost characters"): send it again, after a newline that ends any partial
        line.  Only for commands that can safely run twice (not @btn)."""
        for i in range(tries):
            m = self.mark()
            self.ser.write((('\n' if i else '') + '@' + text + '\n').encode())
            line = self.wait_line('^' + re.escape(answer), m, timeout)
            if line:
                return line
        raise RuntimeError(f'no answer to @{text}')

    def state(self):
        line = self.cmd('state', '@state')
        st = {}
        for item in line.split()[1:]:
            k, _, v = item.partition('=')
            st[k] = int(v) if re.fullmatch(r'-?\d+', v) else v
        return st

    def sw(self, value):
        self.cmd(f'sw {value:04x}', f'@ok sw {value:04X}')     # xil_printf: upper-case hex

    def btn(self, b):
        """One press: never sent twice (a press waiting in the FIFO behind a long
        step would happen twice), so wait for the step to end instead."""
        self.cmd(f'btn {b}', f'@ok btn {b}', timeout=15.0, tries=1)

    def wait_state(self, pred, timeout, every=0.5):
        end = time.time() + timeout
        st = None
        while time.time() < end:
            st = self.state()
            if pred(st):
                return st, True
            time.sleep(every)
        return st, False

    def close(self):
        self.stop = True
        time.sleep(0.1)
        self.ser.close()
        self.log.close()


# ----------------------------------------------------------------------------- relay (node helper)

class Relay:
    def __init__(self, host):
        web = UPLOADER / 'web'
        self.proc = subprocess.Popen(['node', str(HERE / 'relay.mjs'), str(web), host],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.q = queue.Queue()
        self.retries = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.q.put(line)

    def call(self, obj, timeout=120):
        self.proc.stdin.write(json.dumps(obj) + '\n')
        self.proc.stdin.flush()
        try:
            return json.loads(self.q.get(timeout=timeout))
        except queue.Empty:
            raise RuntimeError(f'relay helper: no answer to {obj["op"]}')

    def photo(self, f, fmt, label):
        """One frame.  "ESP32 is offline" right after the FPGA was loaded or a long
        step is the uploader reconnecting to the relay: wait and try again."""
        for _ in range(10):
            r = self.call({'op': 'send', 'file': str(f), 'format': fmt, 'label': label})
            err = str(r.get('error'))
            if r['ok'] or ('offline' not in err and 'disconnected' not in err):
                return r
            # the uploader's relay connection dropped: it reconnects by itself
            self.retries.append(err)
            time.sleep(3)
        return r

    def video(self, f, fmt, count, inflight=None):
        return self.call({'op': 'video', 'file': str(f), 'format': fmt, 'count': count, 'inflight': inflight})

    def watch_start(self, n):
        return self.call({'op': 'watch_start', 'n': n})['ids']

    def watch_peek(self, ids):
        return self.call({'op': 'watch_peek', 'ids': ids})

    def watch_stop(self, ids, jpeg=None):
        return self.call({'op': 'watch_stop', 'ids': ids, 'jpeg': jpeg})

    def close(self):
        try:
            self.call({'op': 'quit'}, timeout=5)
        except Exception:
            pass
        self.proc.kill()


# ----------------------------------------------------------------------------- test images

def make_images(tmp):
    """The bridge's eight labelled 320x320 test pictures as big-endian RGB565 and JPEG."""
    imgs = []
    for png in sorted(IMAGES.glob('*.png')):
        if png.stem.endswith('_64'):
            continue
        label = next(i for i, name in enumerate(LABELS) if f'_{name}_' in png.name)
        im = Image.open(png).convert('RGB')
        assert im.size == (320, 320), png
        raw = bytearray()
        for r, g, b in im.getdata():
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            raw += bytes((v >> 8, v & 0xFF))
        rf = Path(tmp) / (png.stem + '.rgb565')
        rf.write_bytes(raw)
        jf = Path(tmp) / (png.stem + '.jpg')
        im.save(jf, quality=int(os.environ.get('JPEG_QUALITY', '90')))   # JPEG_QUALITY=60: browser-sized frames
        imgs.append({'name': png.stem, 'label': label, 'raw': rf, 'jpg': jf})
    return imgs


def relay_host():
    text = (UPLOADER / 'include' / 'secrets.h').read_text()
    m = re.search(r'CLOUD_URL[^"]*"wss?://([^/"]+)', text)
    if not m:
        sys.exit('no CLOUD_URL in secrets.h')
    return m.group(1)


# ----------------------------------------------------------------------------- the tests

RAW, JPEG = 16, 0
SW0, SW1, SW2, SW3, SW4, SW13, SW14, SW15 = 0x1, 0x2, 0x4, 0x8, 0x10, 0x2000, 0x4000, 0x8000


class Failed(Exception):
    pass


class Bench:
    def __init__(self, fpga, relay, imgs):
        self.f, self.r, self.imgs = fpga, relay, imgs
        self.results = []
        self.notes = []
        self.baseline = {}              # (image, format) -> class with every speed-up on
        self.other_viewers = 0

    # ---- helpers
    def check(self, cond, msg):
        if not cond:
            raise Failed(msg)

    def info(self, msg):
        print('      ' + msg)
        self.notes.append(msg)

    def wifi(self, sw=0):
        self.f.sw(sw)
        st, ok = self.f.wait_state(lambda s: s['mode'] == 'wifi', 10)
        self.check(ok, f'not in Wi-Fi mode: {st}')

    def camera(self, sw=SW15, fps10=None):
        self.f.sw(sw)
        st, ok = self.f.wait_state(lambda s: s['mode'] == 'live', 15)
        self.check(ok, f'camera mode not live: {st}')
        if fps10:
            st, ok = self.f.wait_state(lambda s: s['fps10'] >= fps10, 6)
            self.check(ok, f'live view at {st["fps10"] / 10} fps, want >= {fps10 / 10}')
        return st

    def zoom_to(self, z):
        """BTNL/BTNR until the zoom is z (tests start from a known zoom)."""
        for _ in range(8):
            st = self.f.state()
            if st['zoom'] == z:
                return st
            self.f.btn('L' if st['zoom'] > z else 'R')
            time.sleep(1.2)
        raise Failed(f'could not set zoom {z}: {st}')

    def photo(self, img, fmt, modes=()):
        m = self.f.mark()
        r = self.r.photo(img[('jpg' if fmt == JPEG else 'raw')], fmt, img['label'])
        kind = 'JPEG' if fmt == JPEG else 'RGB565'
        self.check(r['ok'], f'{img["name"]} {kind} photo failed: {r.get("error")}')
        self.check(r['classification'] in LABELS, f'{img["name"]}: class {r["classification"]}')
        line = self.f.wait_line(r'\] modes:', m, 5)
        self.check(line is not None, f'{img["name"]}: no "modes" line on the console')
        for want in modes:
            self.check(want in line, f'{img["name"]}: console says "{line.strip()}", want "{want}"')
        return r

    def same_as_baseline(self, img, fmt, r):
        want = self.baseline.get((img['name'], fmt))
        if want is not None:
            self.check(r['classification'] == want,
                       f'{img["name"]}: {r["classification"]}, all-hardware run said {want}')

    def live_counters(self):
        return self.f.state()

    # ---- Wi-Fi mode
    def t_wifi_photos(self):
        """Every test picture as RGB565 and JPEG with every speed-up on."""
        self.wifi(0)
        right = 0
        for img in self.imgs:
            for fmt in (RAW, JPEG):
                r = self.photo(img, fmt, ('hardware CNN', 'quad offered', 'hardware JPEG', 'caches on', 'LCD 50 MHz'))
                self.baseline[(img['name'], fmt)] = r['classification']
                right += r['classification'] == LABELS[img['label']]
                self.check(r['cnnMs'] is not None and r['cnnMs'] < 5, f'hardware CNN took {r["cnnMs"]} ms')
        self.info(f'{right} of {2 * len(self.imgs)} photos classified as labelled (CNN accuracy, not a pass condition)')

    def t_wifi_sw0_software_cnn(self):
        self.wifi(SW0)
        for img in self.imgs[:3]:
            m = self.f.mark()
            r = self.photo(img, RAW, ('software CNN',))
            self.same_as_baseline(img, RAW, r)
            line = self.f.wait_line(r'software scores', m, 5)
            self.check(line and 'identical to' in line, f'software vs hardware scores: {line}')
            self.check(r['cnnMs'] and r['cnnMs'] > 20, f'software CNN only {r["cnnMs"]} ms?')
        self.info(f'software CNN {r["cnnMs"]:.0f} ms, identical scores to the hardware')

    def t_wifi_sw1_single_spi(self):
        self.wifi(SW1)
        for img in self.imgs[:2]:
            for fmt in (RAW, JPEG):
                self.same_as_baseline(img, fmt, self.photo(img, fmt, ('SPI single-line',)))

    def t_wifi_sw2_software_jpeg(self):
        self.wifi(SW2)
        for img in self.imgs[:3]:
            m = self.f.mark()
            r = self.photo(img, JPEG, ('software JPEG',))
            self.check(self.f.wait_line(r'software JPEG: transfer', m, 5), 'no software JPEG report')
            want = self.baseline.get((img['name'], JPEG))
            if want and r['classification'] != want:
                self.info(f'{img["name"]}: software JPEG -> {r["classification"]}, hardware -> {want}')

    def t_wifi_sw3_caches_off(self):
        self.wifi(SW3)
        img = self.imgs[0]
        r = self.photo(img, RAW, ('caches off',))
        self.same_as_baseline(img, RAW, r)
        self.info(f'caches off: photo round trip {r["totalMs"]:.0f} ms')
        self.wifi(0)
        r = self.photo(img, RAW, ('caches on',))
        self.same_as_baseline(img, RAW, r)

    def t_wifi_sw13_lcd_slow(self):
        self.wifi(SW13)
        img = self.imgs[1]
        self.same_as_baseline(img, RAW, self.photo(img, RAW, ('LCD 25 MHz',)))

    def t_wifi_combined(self):
        """All the slow switches at once (except caches off)."""
        self.wifi(SW0 | SW1 | SW2 | SW13)
        img = self.imgs[2]
        self.same_as_baseline(img, RAW, self.photo(img, RAW, ('software CNN', 'single-line', 'LCD 25 MHz')))
        self.photo(img, JPEG, ('software CNN', 'single-line', 'software JPEG'))

    def _video(self, fmt, count, sw=0):
        self.wifi(sw)
        img = self.imgs[1]
        f = img['jpg'] if fmt == JPEG else img['raw']
        v = self.r.video(f, fmt, count)
        self.check(v.get('ok'), f'video failed: {v}')
        self.check(v['frames'] == count, f'{v["frames"]} of {count} frames answered')
        cls = list(v['classes'])
        self.check(len(cls) == 1 and cls[0] in LABELS, f'video classes {v["classes"]}')
        self.check(v['lcdLast'] is not None, 'no LCD frame counter in the answers')
        self.info(f'{"JPEG" if fmt == JPEG else "RGB565"} video sw={sw:04x}: {v["frames"]} frames at '
                  f'{v["fps"]:.1f} fps ({v["inflight"]} in flight), class {cls[0]}')
        return v

    def t_video_jpeg(self):
        self._video(JPEG, 40)

    def t_video_raw(self):
        self._video(RAW, 20)

    def t_video_slow_switches(self):
        """SW1 (single-line SPI) and SW13 (LCD 25 MHz) apply to video."""
        self._video(JPEG, 15, SW1 | SW13)

    # ---- camera mode
    def t_camera_enter(self):
        st = self.camera(SW15, fps10=200)
        self.check(st['tp'] == 0, 'no OV5640: test bars instead of the camera')
        self.check(st['view'] == 'camera' and st['lcd'] == 50, f'state {st}')
        st, ok = self.f.wait_state(lambda s: s['rate10'] >= 50 and s['cls'] != '-', 5)
        self.check(ok, f'live classification: {st["rate10"] / 10} results/s, class {st["cls"]}')
        if st['stream'] == 'watched':
            self.other_viewers = max(1, st['viewers'])
            self.info(f'someone else is watching the board camera already ({st["viewers"]}); '
                      'the viewer checks allow for them')
        self.info(f'camera live at {st["fps10"] / 10} fps, {st["rate10"] / 10} CNN results/s, class {st["cls"]}')

    def t_camera_refuses_wifi(self):
        self.camera()
        img = self.imgs[0]
        r = self.r.photo(img['jpg'], JPEG, 255)
        self.check(not r['ok'], 'video accepted in camera mode')
        r = self.r.photo(img['raw'], RAW, img['label'])
        self.check(not r['ok'], 'photo accepted in camera mode')

    def t_camera_zoom(self):
        st = self.camera()
        self.zoom_to(1)
        st = self.f.state()
        r0 = st['recov']
        while st['zoom'] > 0:
            self.f.btn('L')
            time.sleep(1.2)
            st = self.f.state()
        top = st['max']
        self.check(top == 3, f'max zoom {top}')
        for z in range(0, top + 1):
            if z > 0:
                m = self.f.mark()
                self.f.btn('R')
                self.check(self.f.wait_line(rf'\[camera\] zoom {z}:', m, 4), f'no zoom {z} message')
            st, ok = self.f.wait_state(lambda s: s['zoom'] == z and s['fps10'] >= 200 and s['mode'] == 'live', 6)
            self.check(ok, f'zoom {z}: {st}')
        for _ in range(top - 1):
            self.f.btn('L')
            time.sleep(1.2)
        st, ok = self.f.wait_state(lambda s: s['zoom'] == 1 and s['fps10'] >= 200, 6)
        self.check(ok, f'back to zoom 1: {st}')
        self.check(st['recov'] == r0, f'{st["recov"] - r0} camera recoveries while zooming')

    def t_camera_sw13_lcd_slow(self):
        """25 MHz LCD: the camera runs at ~13 fps (232 us lines); the LCD shows
        8-12 of them (each redraw of the result band pauses the live view for
        about a frame, ~80 ms at this speed)."""
        self.camera(SW15)
        self.zoom_to(1)
        st = self.camera(SW15 | SW13)
        st, ok = self.f.wait_state(lambda s: s['lcd'] == 25 and 70 <= s['fps10'] <= 170, 8)
        self.check(ok, f'SW13 up: {st}')
        for b, z in (('R', 2), ('R', 3), ('L', 2), ('L', 1)):
            self.f.btn(b)
            st, ok = self.f.wait_state(lambda s: s['zoom'] == z and s['fps10'] >= 70 and s['mode'] == 'live', 6)
            self.check(ok, f'SW13 up, zoom {z}: {st}')
        self.info(f'LCD 25 MHz: {st["fps10"] / 10} fps')
        st = self.camera(SW15, fps10=200)
        self.check(st['lcd'] == 50, f'SW13 down: {st}')

    def t_camera_btnd_info(self):
        self.camera()
        m = self.f.mark()
        self.f.btn('D')
        self.check(self.f.wait_line(r'\[camera\] OV5640, zoom', m, 3), 'BTND: no camera report')
        self.check(self.f.wait_line(r'PCLK \d+ kHz', m, 3), 'BTND: no PCLK line')
        self.check(self.f.wait_line(r'live CNN: .* results/s', m, 3), 'BTND: no live CNN line')

    def _shot(self, soft):
        st = self.f.state()
        m = self.f.mark()
        self.f.btn('C')
        n = st['shots'] + 1
        line = self.f.wait_line(rf'\[shot {n}\] capture \(', m, 4)
        self.check(line and ('software' if soft else 'hardware') in line, f'shot {n}: {line}')
        res = self.f.wait_line(rf'\[shot {n}\] \w+ \(expected', m, 20 if soft else 4)
        self.check(res is not None, f'shot {n}: no result')
        st = self.f.state()
        self.check(st['mode'] == 'result' and st['shots'] == n, f'after BTNC: {st}')
        return n, res

    def t_camera_btnc_shot_hw(self):
        self.camera()
        n, res = self._shot(False)
        self.f.btn('U')
        st, ok = self.f.wait_state(lambda s: s['mode'] == 'live', 3)
        self.check(ok, f'BTNU: not back live: {st}')
        self.info(res.strip())

    def t_camera_btnc_shot_sw0(self):
        self.camera(SW15 | SW0)
        m = self.f.mark()
        n, res = self._shot(True)
        line = self.f.wait_line(r'software scores', m, 5)
        self.check(line and 'identical to' in line, f'shot software scores: {line}')
        st, ok = self.f.wait_state(lambda s: s['mode'] == 'live', 9)
        self.check(ok, f'not back live after the hold: {st}')
        self.camera(SW15)

    def t_camera_btnc_twice(self):
        """BTNC during a result goes live and captures again."""
        self.camera()
        n1, _ = self._shot(False)
        time.sleep(0.5)
        n2, _ = self._shot(False)
        self.check(n2 == n1 + 1, 'second shot')
        self.f.btn('U')
        self.f.wait_state(lambda s: s['mode'] == 'live', 3)

    # ---- website stream
    def _watch(self, n, seconds, jpeg=None):
        ids = self.r.watch_start(n)
        time.sleep(seconds / 2)
        st = self.f.state()
        time.sleep(seconds / 2)
        res = self.r.watch_stop(ids, jpeg)
        return st, list(res.values())

    def t_stream_one_viewer(self):
        st0 = self.camera()
        self.check(st0['stream'] in ('on', 'watched') and st0['rgb'] in ('green', 'red'), f'before: {st0}')
        if st0['stream'] == 'watched':          # someone else has the page open
            self.other_viewers = max(1, st0['viewers'])
        seq0 = st0['seq']
        st, (v,) = self._watch(1, 10, str(HERE / 'board_test_last_frame.jpg'))
        self.check(v['error'] is None, f'viewer error {v["error"]}')
        self.check(any(s.get('camera') == 'live' for s in v['statuses']), f'statuses {v["statuses"]}')
        self.check(v['frames'] >= 30, f'{v["frames"]} frames in 10 s')
        self.check(st['stream'] == 'watched' and st['rgb'] == 'red', f'while watched: {st}')
        self.check(st['seq'] > seq0, 'FPGA frame sequence did not move')
        self.check(st['abort'] == st0['abort'] and st['capbad'] == st0['capbad'], f'stream errors: {st}')
        if st['viewers'] >= 0:
            self.check(st['viewers'] == 1 + self.other_viewers and st['shown'] == st['viewers'],
                       f'viewer count {st["viewers"]}, display {st["shown"]}')
        self.info(f'1 viewer: {v["fps"]:.1f} fps, {v["avgBytes"]} bytes/frame, classes {v["classes"]}; '
                  f'7-segment viewers {st["shown"]}')
        if not self.other_viewers:
            st, ok = self.f.wait_state(lambda s: s['rgb'] == 'green' and s['stream'] == 'on', 4)
            self.check(ok, f'viewer left: {st}')
            self.check(st['shown'] == 0, f'7-segment still shows {st["shown"]} viewers')

    def t_stream_three_viewers(self):
        self.camera()
        st, vs = self._watch(3, 10)
        for v in vs:
            self.check(v['error'] is None and v['frames'] >= 20, f'viewer: {v["frames"]} frames, {v["error"]}')
        if st['viewers'] < 0:
            self.check(False, 'the ESP32 firmware does not send the viewer count (7-segment shows "--")')
        self.check(st['viewers'] == 3 + self.other_viewers and st['shown'] == st['viewers'],
                   f'viewer count {st["viewers"]}, display {st["shown"]}')
        rates = ', '.join(f"{v['fps']:.1f}" for v in vs)
        self.info(f'3 viewers: {rates} fps; 7-segment shows {st["shown"]}')

    def t_stream_sw14_off(self):
        self.camera()
        ids = self.r.watch_start(1)
        time.sleep(4)
        self.f.sw(SW15 | SW14)
        st, ok = self.f.wait_state(lambda s: s['stream'] == 'off' and s['rgb'] == 'off', 3)
        self.check(ok, f'SW14 up: {st}')
        self.check(st['shown'] == -2, f'7-segment shows {st["shown"]}, want 0FF')
        time.sleep(4)
        peek = list(self.r.watch_peek(ids).values())[0]
        self.check(any(s.get('camera') == 'off' for s in peek['statuses']), f'viewer not told: {peek["statuses"]}')
        self.check(peek['msSinceLastFrame'] is not None and peek['msSinceLastFrame'] > 2000,
                   f'frames still arriving ({peek["msSinceLastFrame"]} ms ago)')
        n_off = peek['frames']
        self.f.sw(SW15)
        time.sleep(6)
        v = list(self.r.watch_stop(ids).values())[0]
        self.check(v['frames'] > n_off + 10, f'stream did not resume: {n_off} -> {v["frames"]} frames')
        self.check(v['statuses'][-1].get('camera') == 'live', f'last status {v["statuses"][-1]}')

    # ---- CNN view
    def t_cnn_view(self):
        self.camera(SW15)
        self.zoom_to(1)
        m = self.f.mark()
        st = self.camera(SW15 | SW4)
        self.check(self.f.wait_line(r'what the CNN sees \(SW4 up\)', m, 3) or st['view'] == 'cnn', 'no SW4 message')
        st, ok = self.f.wait_state(lambda s: s['view'] == 'cnn' and s['fps10'] >= 40, 6)
        self.check(ok, f'CNN view: {st}')
        r0 = st['res']
        time.sleep(2)
        st = self.f.state()
        self.check(st['res'] > r0 + 10 and st['recov'] == 0 or st['res'] > r0 + 10, f'CNN results {r0} -> {st["res"]}')
        self.info(f'CNN view: {st["fps10"] / 10} pictures/s, {st["rate10"] / 10} CNN results/s, class {st["cls"]}')
        for b, z in (('R', 2), ('L', 1)):
            self.f.btn(b)
            st, ok = self.f.wait_state(lambda s: s['zoom'] == z and s['view'] == 'cnn' and s['fps10'] >= 40, 6)
            self.check(ok, f'CNN view zoom {z}: {st}')
        n, _ = self._shot(False)
        self.f.btn('U')
        st, ok = self.f.wait_state(lambda s: s['mode'] == 'live' and s['view'] == 'cnn' and s['fps10'] >= 40, 6)
        self.check(ok, f'CNN view after a shot: {st}')
        st, (v,) = self._watch(1, 6)
        self.check(v['frames'] >= 15, f'stream in the CNN view: {v["frames"]} frames')
        self.check(st['view'] == 'cnn', f'{st}')

    def t_cnn_view_lcd_slow(self):
        self.camera(SW15 | SW4 | SW13)
        st, ok = self.f.wait_state(lambda s: s['view'] == 'cnn' and s['lcd'] == 25 and s['fps10'] >= 30, 8)
        self.check(ok, f'CNN view, LCD 25 MHz: {st}')
        self.info(f'CNN view at 25 MHz: {st["fps10"] / 10} pictures/s')

    def t_cnn_view_off(self):
        m = self.f.mark()
        st = self.camera(SW15 | SW4)
        self.f.wait_state(lambda s: s['view'] == 'cnn', 4)
        self.f.sw(SW15)
        self.check(self.f.wait_line(r'camera view \(SW4 down\)', m, 3), 'no SW4-down message')
        st, ok = self.f.wait_state(lambda s: s['view'] == 'camera' and s['fps10'] >= 200, 6)
        self.check(ok, f'back to the camera view: {st}')

    # ---- modes back and forth
    def t_mode_switching(self):
        """Camera mode on and off: live at full rate every time, no watchdog recovery."""
        img = self.imgs[3]
        r0 = self.f.state()['recov']
        m = self.f.mark()
        for i in range(6):
            self.camera(SW15, fps10=200)
            self.wifi(0)
        st = self.f.state()
        self.check(st['recov'] == r0, f'{st["recov"] - r0} watchdog recoveries on entering camera mode')
        woke = sum('after standby' in l for l in self.f.since(m))
        if woke:
            self.info(f'{woke} of 6 camera wake-ups needed a fresh sensor setup (no PCLK after standby)')
        self.same_as_baseline(img, RAW, self.photo(img, RAW))
        st = self.camera(SW15, fps10=200)
        self.wifi(0)
        v = self.r.video(img['jpg'], JPEG, 10)
        self.check(v.get('ok') and v['frames'] == 10, f'video after the mode changes: {v}')

    def t_timing_stress(self):
        """40 zoom and SW13 changes (each puts the OV5640 through standby): live
        at full rate after every one, never a watchdog recovery."""
        self.camera(SW15)
        self.zoom_to(1)
        r0 = self.f.state()['recov']
        for i in range(10):
            for b, z in (('R', 2), ('L', 1)):
                self.f.btn(b)
                st, ok = self.f.wait_state(lambda s: s['zoom'] == z and s['fps10'] >= 150, 6)
                self.check(ok, f'round {i} zoom {z}: {st}')
            for sw, lo in ((SW15 | SW13, 70), (SW15, 150)):
                self.f.sw(sw)
                st, ok = self.f.wait_state(lambda s: s['fps10'] >= lo and s['lcd'] == (25 if sw & SW13 else 50), 8)
                self.check(ok, f'round {i} sw {sw:04x}: {st}')
        st = self.f.state()
        self.check(st['recov'] == r0, f'{st["recov"] - r0} watchdog recoveries')
        if st.get('redo'):
            self.info(f'timing stress: {st["redo"]} quick re-setup(s) so far this boot')

    def t_console_clean(self):
        """Nothing alarming on the console during the whole run."""
        bad = re.compile(r'\[link error\]|DIFFERENT from|timed out|CNN error|downscaler wrote|LCD frozen|'
                         r'resetting and setting up|frame failed|FAILED|Camera lost')
        hits = [l for l in self.f.since(0) if bad.search(l)]
        redo = [l for l in self.f.since(0) if 'setting the OV5640 up again' in l]
        if redo:
            self.info(f'{len(redo)} quick camera re-setup(s) after a standby wake gave no frames '
                      '(handled at once, ~0.2 s)')
        self.check(not hits, f'{len(hits)} console lines: ' + ' | '.join(hits[:5]))

    TESTS = [
        't_wifi_photos', 't_wifi_sw0_software_cnn', 't_wifi_sw1_single_spi', 't_wifi_sw2_software_jpeg',
        't_wifi_sw3_caches_off', 't_wifi_sw13_lcd_slow', 't_wifi_combined',
        't_video_jpeg', 't_video_raw', 't_video_slow_switches',
        't_camera_enter', 't_camera_refuses_wifi', 't_camera_zoom', 't_camera_sw13_lcd_slow',
        't_camera_btnd_info', 't_camera_btnc_shot_hw', 't_camera_btnc_shot_sw0', 't_camera_btnc_twice',
        't_stream_one_viewer', 't_stream_three_viewers', 't_stream_sw14_off',
        't_cnn_view', 't_cnn_view_lcd_slow', 't_cnn_view_off',
        't_mode_switching', 't_timing_stress', 't_console_clean',
    ]

    def run(self, only):
        for name in self.TESTS:
            if only and not any(o in name for o in only):
                continue
            label = name[2:]
            print(f'  {label} ...', flush=True)
            self.f.note(f'test {label}')
            t0 = time.time()
            try:
                getattr(self, name)()
                status, detail = 'PASS', ''
            except Failed as e:
                status, detail = 'FAIL', str(e)
            except Exception as e:      # noqa: BLE001 - a broken step fails the test, not the run
                status, detail = 'FAIL', f'{type(e).__name__}: {e}'
            dt = time.time() - t0
            self.results.append((label, status, detail, dt))
            print(f'  {status} {label} ({dt:.0f} s){": " + detail if detail else ""}', flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', default='COM12', help='FPGA console (USB-UART), default COM12')
    ap.add_argument('--only', nargs='*', help='run the tests whose names contain any of these')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--load', action='store_true', help='load final_application.elf over JTAG first (xsdb)')
    args = ap.parse_args()
    if args.list:
        print('\n'.join(t[2:] for t in Bench.TESTS))
        return 0

    if args.load:
        tcl = HERE / 'load_app.tcl'
        xsdb = os.environ.get('XSDB', r'C:\AMDDesignTools\2026.1\Vitis\bin\xsdb.bat')
        subprocess.run([xsdb, str(tcl)], check=True, cwd=ROOT)
        time.sleep(4)

    host = relay_host()
    print(f'relay {host[:3]}...{host[-3:]} (from secrets.h), FPGA console {args.port}')
    with tempfile.TemporaryDirectory() as tmp:
        imgs = make_images(tmp)
        fpga = Fpga(args.port, HERE / 'board_test_console.log')
        relay = Relay(host)
        bench = Bench(fpga, relay, imgs)
        try:
            st = fpga.state()
            print(f'app answers: mode {st["mode"]}, board switches handed over to the test')
            bench.run(args.only)
        finally:
            try:
                line = fpga.cmd('sw -', '@ok sw board')
                print(f'switches given back to the board ({line.split()[-1]})')
            except Exception as e:      # noqa: BLE001
                print(f'could not give the switches back: {e}')
            relay.close()
            time.sleep(0.5)
            fpga.close()

    print('\nSUMMARY')
    for label, status, detail, dt in bench.results:
        print(f'  {status}  {label:28s} {dt:5.0f} s  {detail}')
    fails = sum(s == 'FAIL' for _, s, _, _ in bench.results)
    print(f'\n{len(bench.results) - fails} passed, {fails} failed')
    if relay.retries:
        bench.notes.append(f'{len(relay.retries)} photo(s) resent after the ESP32 relay link dropped: '
                           + ', '.join(sorted(set(relay.retries))))
    if bench.notes:
        print('\nMeasurements:')
        for n in bench.notes:
            print('  ' + n)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
