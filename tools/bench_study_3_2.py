#!/usr/bin/env python3
"""Study §3.2: Measure the 'no second JPEG round-trip' pipeline on Cardputer Zero.

Benchmarks (3280x2464, 5 reps each, median):
  1. Cross-process IPC transport for one 8 MP RGB frame (24.2 MB):
       - /dev/shm SharedMemory (raw memoryview, Image.frombuffer, Image.frombytes)
       - AF_UNIX stream socket (raw RGB, in-memory BMP, in-memory PNG lvl=1)
  2. Pipeline A1 (Drop-in no-double-JPEG):
       capture_request(BGR888) -> /dev/shm -> stream.stop() ->
       worker (Image.frombytes + shipped GpuFilm + Pillow q93 4:2:2) -> stream.start()
  3. Pipeline A2 (No-double-JPEG + camera pause instead of Picamera2 teardown/reopen):
       capture_request(BGR888) -> /dev/shm -> picam.stop() ->
       worker (Image.frombytes + shipped GpuFilm + Pillow q93 4:2:2) -> picam.start(video)
  4. Pipeline B (Zero-Pillow GPU worker, IN-PLACE single 32 MB XBGR8888 shm buffer!):
       capture_request(XBGR8888) -> 32 MB /dev/shm -> picam.stop() ->
       worker (direct 205x154 glow + GL_RGBA upload + GLES2 + GL_RGBA readback IN-PLACE
       into the same shm + libturbojpeg TJPF_RGBA direct encode) -> picam.start(video)
       Tested for LUT 13^3 (4:2:2 & 4:2:0) and LUT 33^3 (4:2:2), plus pixel-diff vs shipped!
  5. Native 4-core C (gcc -O3 -fopenmp) 8 MP 3D LUT + halation + grain micro-benchmark
       to establish the measured Cortex-A53 native compute floor for §5 verdict table.

Does NOT modify /usr/lib/filmbox/filmbox.py.
Run on Cardputer Zero (stop FilmBox UI first):
  python3 tools/bench_study_3_2.py
"""
import ctypes
import gc
import importlib.util
import io
import json
import os
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from multiprocessing import shared_memory
from pathlib import Path

W, H = 3280, 2464
RAW_RGB_BYTES = W * H * 3
RAW_RGBA_BYTES = W * H * 4
FILMBOX_PATH = os.environ.get("FILMBOX_PY", "/usr/lib/filmbox/filmbox.py")


# =============================================================================
# Worker subprocess mode (clean main-thread EGL, NO NumPy imported!)
# =============================================================================
def _load_turbojpeg():
    lib = ctypes.CDLL("libturbojpeg.so.0")
    lib.tjInitCompress.restype = ctypes.c_void_p
    lib.tjDestroy.argtypes = [ctypes.c_void_p]
    lib.tjDestroy.restype = ctypes.c_int
    lib.tjFree.argtypes = [ctypes.c_void_p]
    lib.tjCompress2.argtypes = [
        ctypes.c_void_p,                  # handle
        ctypes.c_void_p,                  # srcBuf
        ctypes.c_int,                     # width
        ctypes.c_int,                     # pitch
        ctypes.c_int,                     # height
        ctypes.c_int,                     # pixelFormat (TJPF_RGB=0, TJPF_RGBA=7)
        ctypes.POINTER(ctypes.c_void_p),  # jpegBuf
        ctypes.POINTER(ctypes.c_ulong),   # jpegSize
        ctypes.c_int,                     # jpegSubsamp (TJSAMP_422=1, TJSAMP_420=2)
        ctypes.c_int,                     # jpegQual
        ctypes.c_int,                     # flags
    ]
    lib.tjCompress2.restype = ctypes.c_int
    return lib


def _open_shm_notrack(name):
    try:
        return shared_memory.SharedMemory(name=name, track=False)
    except TypeError:
        return shared_memory.SharedMemory(name=name)


def run_worker_process():
    """Dedicated GPU worker subprocess (owns EGL on main thread, zero NumPy)."""
    sys.argv = [FILMBOX_PATH, "_gpu-worker"]
    spec = importlib.util.spec_from_file_location("fb", FILMBOX_PATH)
    fb = importlib.util.module_from_spec(spec)
    sys.modules["fb"] = fb
    spec.loader.exec_module(fb)

    from PIL import Image, ImageFilter

    t0 = time.monotonic()
    gpu = fb.GpuFilm()
    tj = _load_turbojpeg()
    tj_handle = tj.tjInitCompress()
    libc = ctypes.CDLL("libc.so.6")
    libc.memmove.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
    libc.memmove.restype = ctypes.c_void_p

    # Allocate a 512x512 RGBA source texture alongside gpu.src_tex so Pipeline B
    # can upload XBGR8888 (RGBX) 4-byte-aligned tiles cleanly without reallocating.
    tile = gpu.tile
    src_rgba_tex = ctypes.c_uint()
    gpu._make_current()
    try:
        gl = gpu.gl
        gl.glGenTextures(1, ctypes.byref(src_rgba_tex))
        gl.glActiveTexture(fb.GL_TEXTURE0)
        gl.glBindTexture(fb.GL_TEX2D, src_rgba_tex)
        for p, v in ((fb.GL_MIN_F, fb.GL_NEAREST), (fb.GL_MAG_F, fb.GL_NEAREST),
                     (fb.GL_WRAP_S, fb.GL_CLAMP), (fb.GL_WRAP_T, fb.GL_CLAMP)):
            gl.glTexParameteri(fb.GL_TEX2D, p, v)
        gl.glTexImage2D(fb.GL_TEX2D, 0, fb.GL_RGBA, tile, tile, 0,
                        fb.GL_RGBA, fb.GL_UBYTE, None)
    finally:
        gpu._release_current()

    tile_buf = ctypes.create_string_buffer(tile * tile * 4)
    tile_buf_ptr = ctypes.addressof(tile_buf)

    # Pre-compute direct 205x154 subsample coordinates (matches build_glow final size!)
    gw, gh = max(1, (W // 4) // 4), max(1, (H // 4) // 4)  # 205 x 154
    ys_sub = [int((y + 0.5) * H / gh) for y in range(gh)]
    xs_sub_4 = [int((x + 0.5) * W / gw) * 4 for x in range(gw)]

    def emit(obj):
        sys.stdout.write(json.dumps(obj) + "\n")
        sys.stdout.flush()

    def build_fast_glow_rgba(shm_mv, cube_path, cf):
        """Sample directly from 4bpp RGBX shm to 205x154 (skipping 820x616 intermediate)."""
        row_bytes = W * 4
        small_buf = bytearray(gw * gh * 3)
        pos = 0
        for sy in ys_sub:
            r0 = sy * row_bytes
            for sx4 in xs_sub_4:
                i = r0 + sx4
                small_buf[pos] = shm_mv[i]
                small_buf[pos + 1] = shm_mv[i + 1]
                small_buf[pos + 2] = shm_mv[i + 2]
                pos += 3
        small = Image.frombytes("RGB", (gw, gh), bytes(small_buf))
        if fb._colour_fix_active(cf):
            small = fb._fix_magenta_band(small, cf)
        small = small.filter(fb.load_cube_lut(str(cube_path)))
        mono = fb.is_monochrome_cube(cube_path)

        def ramp(v):
            if v < 210:
                return 0
            return min(255, (v - 210) * 255 // 45)

        mask = small.convert("L").point(ramp)
        if mono:
            glow = Image.merge("RGB", (mask, mask, mask))
        else:
            glow = Image.merge("RGB", (mask,
                                       mask.point(lambda v: int(v * 0.72)),
                                       mask.point(lambda v: int(v * 0.42))))
        glow = glow.filter(ImageFilter.GaussianBlur(1.0))
        glow = glow.point(lambda v: int(v * 0.6))
        return glow

    def encode_rgba_ptr_turbojpeg(buf_ptr, out_path, quality=93, subsamp=1):
        jpeg_buf = ctypes.c_void_p(0)
        jpeg_size = ctypes.c_ulong(0)
        t_enc0 = time.monotonic()
        rc = tj.tjCompress2(
            tj_handle,
            ctypes.c_void_p(buf_ptr),
            W, W * 4, H,
            7,  # TJPF_RGBA
            ctypes.byref(jpeg_buf),
            ctypes.byref(jpeg_size),
            subsamp,  # 1=TJSAMP_422, 2=TJSAMP_420
            quality,
            0,
        )
        t_enc = time.monotonic() - t_enc0
        if rc != 0:
            raise RuntimeError(f"tjCompress2 failed rc={rc}")
        t_wr0 = time.monotonic()
        try:
            data = ctypes.string_at(jpeg_buf.value, jpeg_size.value)
        finally:
            tj.tjFree(jpeg_buf)
        p = Path(out_path)
        tmp = p.with_name("." + p.name + ".tmp")
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, p)
        t_wr = time.monotonic() - t_wr0
        return t_enc, t_wr, len(data)

    emit({
        "event": "ready",
        "init_ms": round((time.monotonic() - t0) * 1000.0, 1),
        "renderer": gpu.renderer,
        "mem": fb._proc_mem_str(),
        "has_numpy": "numpy" in sys.modules,
    })

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        req = json.loads(line)
        cmd = req["cmd"]
        if cmd == "quit":
            break

        if cmd == "ipc_shm":
            t0 = time.monotonic()
            shm = _open_shm_notrack(req["shm_name"])
            mode = req["mode"]
            if mode == "raw_mv":
                _ = shm.buf[0] + shm.buf[RAW_RGB_BYTES - 1]
                t_open = time.monotonic() - t0
            elif mode == "frombuffer":
                im = Image.frombuffer("RGB", (W, H), shm.buf, "raw", "RGB", 0, 1)
                _ = im.getpixel((0, 0))
                t_open = time.monotonic() - t0
                del im
            elif mode == "frombytes":
                im = Image.frombytes("RGB", (W, H), shm.buf[:RAW_RGB_BYTES])
                t_open = time.monotonic() - t0
                del im
            shm.close()
            gc.collect()
            emit({"event": "done", "worker_ms": round(t_open * 1000.0, 1), "mem": fb._proc_mem_str()})

        elif cmd == "ipc_sock":
            sock_path = req["sock_path"]
            fmt = req["fmt"]
            expected = int(req["nbytes"])
            srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                os.unlink(sock_path)
            except OSError:
                pass
            srv.bind(sock_path)
            srv.listen(1)
            emit({"event": "listening"})
            conn, _ = srv.accept()
            t0 = time.monotonic()
            # Pre-allocate exact bytearray and recv_into to minimize peak RAM
            buf = bytearray(expected)
            mv = memoryview(buf)
            got = 0
            while got < expected:
                n = conn.recv_into(mv[got:], min(262144, expected - got))
                if not n:
                    break
                got += n
            mv.release()
            conn.close()
            srv.close()
            t_recv = time.monotonic() - t0
            t_dec0 = time.monotonic()
            if fmt in ("bmp", "png"):
                im = Image.open(io.BytesIO(buf)).convert("RGB")
                del im
            t_dec = time.monotonic() - t_dec0
            del buf
            gc.collect()
            emit({
                "event": "done",
                "recv_ms": round(t_recv * 1000.0, 1),
                "dec_ms": round(t_dec * 1000.0, 1),
                "total_ms": round((t_recv + t_dec) * 1000.0, 1),
                "mem": fb._proc_mem_str(),
            })

        elif cmd == "render_a":
            t_start = time.monotonic()
            shm = _open_shm_notrack(req["shm_name"])
            t_load0 = time.monotonic()
            img = Image.frombytes("RGB", (W, H), shm.buf[:RAW_RGB_BYTES])
            shm.close()
            t_load = time.monotonic() - t_load0

            cf = fb._normalize_colour_fix(req.get("colour_fix"))
            t_gpu0 = time.monotonic()
            res = gpu.apply(img, req["cube"], True, fb.GRAIN_STRENGTH, colour_fix=cf)
            t_gpu = time.monotonic() - t_gpu0

            t_sav0 = time.monotonic()
            fb._atomic_save_image(res, req["out_path"], "JPEG", quality=93, subsampling=1)
            t_sav = time.monotonic() - t_sav0
            kb = round(Path(req["out_path"]).stat().st_size / 1024.0, 1)
            del img, res
            gc.collect()
            emit({
                "event": "done",
                "load_shm_ms": round(t_load * 1000.0, 1),
                "gpu_ms": round(t_gpu * 1000.0, 1),
                "save_ms": round(t_sav * 1000.0, 1),
                "worker_total_ms": round((time.monotonic() - t_start) * 1000.0, 1),
                "out_kb": kb,
                "mem": fb._proc_mem_str(),
            })

        elif cmd == "render_b_inplace":
            # Zero-Pillow IN-PLACE GPU render on single 32 MB XBGR8888 (RGBX) shm!
            t_start = time.monotonic()
            shm = _open_shm_notrack(req["shm_name"])
            shm_mv = shm.buf
            shm_c = (ctypes.c_char * RAW_RGBA_BYTES).from_buffer(shm_mv)
            shm_ptr = ctypes.addressof(shm_c)
            cf = fb._normalize_colour_fix(req.get("colour_fix"))
            cube_path = req["cube"]
            subsamp = int(req.get("subsamp", 1))

            t_glow0 = time.monotonic()
            glow = build_fast_glow_rgba(shm_mv, cube_path, cf)
            t_glow = time.monotonic() - t_glow0

            gl = gpu.gl
            t_setup0 = time.monotonic()
            gpu._make_current()
            try:
                gpu._upload_lut(cube_path)
                gpu._upload_glow(glow)
                grain_norm = max(0.0, float(fb.GRAIN_STRENGTH)) * 1.2 / 255.0
                cf_r, cf_g, cf_b, cf_sky = cf
                gl.glUseProgram(gpu.prog)
                gl.glVertexAttribPointer(gpu.pos_loc, 2, fb.GL_FLOAT, 0, 0, gpu._quad)
                gl.glEnableVertexAttribArray(gpu.pos_loc)
                gl.glUniform1f(gpu.uniforms["n"], ctypes.c_float(gpu.lut_size))
                gl.glUniform1f(gpu.uniforms["grainAmp"], ctypes.c_float(grain_norm))
                gl.glUniform1f(gpu.uniforms["glowMix"], ctypes.c_float(1.0))
                gl.glUniform4f(gpu.uniforms["colourFix"],
                               ctypes.c_float(cf_r), ctypes.c_float(cf_g),
                               ctypes.c_float(cf_b), ctypes.c_float(cf_sky))
                gl.glUniform2f(gpu.uniforms["imgSize"], ctypes.c_float(W), ctypes.c_float(H))
                gl.glBindFramebuffer(fb.GL_FBO, gpu.fb)
                gl.glActiveTexture(fb.GL_TEXTURE0)
                gl.glBindTexture(fb.GL_TEX2D, src_rgba_tex)
                gl.glPixelStorei(0x0CF5, 4)
                t_setup = time.monotonic() - t_setup0

                t_pack = t_up = t_draw = t_read = t_unpack = 0.0
                stride = W * 4
                memmove = libc.memmove

                for y in range(0, H, tile):
                    rows = min(tile, H - y)
                    for x in range(0, W, tile):
                        cols = min(tile, W - x)
                        row_b = cols * 4
                        base = shm_ptr + y * stride + x * 4

                        ta = time.monotonic()
                        for r in range(rows):
                            memmove(tile_buf_ptr + r * row_b, base + r * stride, row_b)
                        tb = time.monotonic()
                        gl.glTexSubImage2D(fb.GL_TEX2D, 0, 0, 0, cols, rows,
                                           fb.GL_RGBA, fb.GL_UBYTE, ctypes.c_void_p(tile_buf_ptr))
                        tc = time.monotonic()
                        gl.glViewport(0, 0, cols, rows)
                        gl.glUniform2f(gpu.uniforms["blockSize"],
                                       ctypes.c_float(cols), ctypes.c_float(rows))
                        gl.glUniform2f(gpu.uniforms["uvScale"],
                                       ctypes.c_float(cols / float(tile)),
                                       ctypes.c_float(rows / float(tile)))
                        gl.glUniform2f(gpu.uniforms["blockOrigin"],
                                       ctypes.c_float(x), ctypes.c_float(y))
                        gl.glDrawArrays(fb.GL_STRIP, 0, 4)
                        td = time.monotonic()
                        gl.glReadPixels(0, 0, cols, rows, fb.GL_RGBA, fb.GL_UBYTE,
                                        ctypes.c_void_p(tile_buf_ptr))
                        te = time.monotonic()
                        for r in range(rows):
                            memmove(base + r * stride, tile_buf_ptr + r * row_b, row_b)
                        tf = time.monotonic()

                        t_pack += tb - ta
                        t_up += tc - tb
                        t_draw += td - tc
                        t_read += te - td
                        t_unpack += tf - te
            finally:
                gpu._glow_ref = None
                gpu._release_current()

            t_enc, t_wr, nbytes = encode_rgba_ptr_turbojpeg(
                shm_ptr, req["out_path"], quality=93, subsamp=subsamp
            )
            del shm_c, glow
            shm_mv.release()
            shm.close()
            gc.collect()
            emit({
                "event": "done",
                "glow_ms": round(t_glow * 1000.0, 1),
                "setup_ms": round(t_setup * 1000.0, 1),
                "t2_pack_ms": round(t_pack * 1000.0, 1),
                "t2_gl_texsub_ms": round(t_up * 1000.0, 1),
                "t3_draw_ms": round(t_draw * 1000.0, 1),
                "t3_readpixels_ms": round(t_read * 1000.0, 1),
                "t3_unpack_ms": round(t_unpack * 1000.0, 1),
                "gpu_total_ms": round((t_glow + t_setup + t_pack + t_up + t_draw + t_read + t_unpack) * 1000.0, 1),
                "t4_tj_enc_ms": round(t_enc * 1000.0, 1),
                "t4_write_ms": round(t_wr * 1000.0, 1),
                "t4_save_ms": round((t_enc + t_wr) * 1000.0, 1),
                "worker_total_ms": round((time.monotonic() - t_start) * 1000.0, 1),
                "out_kb": round(nbytes / 1024.0, 1),
                "mem": fb._proc_mem_str(),
            })

    tj.tjDestroy(tj_handle)


# =============================================================================
# Parent benchmark orchestrator
# =============================================================================
def ms(sec):
    return round(sec * 1000.0, 1)


def med(vals):
    return statistics.median(vals)


class BenchWorker:
    def __init__(self):
        self.proc = subprocess.Popen(
            [sys.executable, "-u", str(Path(__file__).resolve()), "--worker"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=sys.stderr,
            text=True,
            bufsize=1,
        )
        t0 = time.monotonic()
        line = self.proc.stdout.readline()
        self.ready_msg = json.loads(line)
        self.spawn_ms = ms(time.monotonic() - t0)

    def send(self, obj):
        self.proc.stdin.write(json.dumps(obj) + "\n")
        self.proc.stdin.flush()

    def recv(self):
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError(f"worker exited rc={self.proc.poll()}")
        return json.loads(line)

    def call(self, obj):
        self.send(obj)
        return self.recv()

    def close(self):
        try:
            self.send({"cmd": "quit"})
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.terminate()


def run_native_c_cpu_bench(sample_rgb_bytes, lut_path):
    """Compile and run a 4-core OpenMP C benchmark of 3D LUT + halation + grain on Cortex-A53."""
    spec = importlib.util.spec_from_file_location("fb", FILMBOX_PATH)
    fb = importlib.util.module_from_spec(spec)
    sys.modules["fb"] = fb
    spec.loader.exec_module(fb)

    size, data, _ = fb.read_cube(str(lut_path))
    c_src = r"""
#include <math.h>
#include <omp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static inline float hash2(float x, float y) {
    float qx = fmodf(floorf(x), 251.0f);
    float qy = fmodf(floorf(y), 251.0f);
    float v = (qx * 17.31f + qy * 43.17f) * (qx * 0.13f + qy * 0.07f + 1.13f);
    return v - floorf(v);
}

int main(int argc, char **argv) {
    int w = 3280, h = 2464;
    int n = atoi(argv[1]);
    int threads = atoi(argv[2]);
    omp_set_num_threads(threads);

    size_t npix = (size_t)w * h;
    uint8_t *img = (uint8_t *)malloc(npix * 3);
    uint8_t *out = (uint8_t *)malloc(npix * 3);
    uint8_t *lut = (uint8_t *)malloc((size_t)n * n * n * 3);
    uint8_t *glow = (uint8_t *)calloc((size_t)(w/16) * (h/16) * 3, 1);

    FILE *f = fopen(argv[3], "rb");
    fread(img, 1, npix * 3, f); fclose(f);
    f = fopen(argv[4], "rb");
    fread(lut, 1, (size_t)n * n * n * 3, f); fclose(f);

    float scale = (float)(n - 1) / 255.0f;
    float cf_r = 1.0f, cf_g = 1.0f, cf_b = 1.0f, cf_sky = 0.25f;
    float grain_amp = 5.0f * 1.2f;
    int gw = w / 16, gh = h / 16;

    for (int rep = 0; rep < 4; rep++) {
        double t0 = now_ms();
        #pragma omp parallel for schedule(static)
        for (int y = 0; y < h; y++) {
            int gy = y * gh / h;
            if (gy >= gh) gy = gh - 1;
            const uint8_t *src = img + (size_t)y * w * 3;
            uint8_t *dst = out + (size_t)y * w * 3;
            const uint8_t *grow = glow + (size_t)gy * gw * 3;
            for (int x = 0; x < w; x++) {
                float r = src[3*x] * cf_r;
                float g = src[3*x+1] * cf_g;
                float b = src[3*x+2] * cf_b;
                if (b > g) { g += (b - g) * cf_sky; if (g > 255.0f) g = 255.0f; }

                float rf = r * scale, gf = g * scale, bf = b * scale;
                int r0 = (int)rf, g0 = (int)gf, b0 = (int)bf;
                int r1 = r0 + 1 < n ? r0 + 1 : n - 1;
                int g1 = g0 + 1 < n ? g0 + 1 : n - 1;
                int b1 = b0 + 1 < n ? b0 + 1 : n - 1;
                float dr = rf - r0, dg = gf - g0, db = bf - b0;

                int i000 = ((b0 * n + g0) * n + r0) * 3;
                int i100 = ((b0 * n + g0) * n + r1) * 3;
                int i010 = ((b0 * n + g1) * n + r0) * 3;
                int i110 = ((b0 * n + g1) * n + r1) * 3;
                int i001 = ((b1 * n + g0) * n + r0) * 3;
                int i101 = ((b1 * n + g0) * n + r1) * 3;
                int i011 = ((b1 * n + g1) * n + r0) * 3;
                int i111 = ((b1 * n + g1) * n + r1) * 3;

                float col[3];
                int gx = x * gw / w; if (gx >= gw) gx = gw - 1;
                for (int c = 0; c < 3; c++) {
                    float c00 = lut[i000+c] + (lut[i100+c] - lut[i000+c]) * dr;
                    float c10 = lut[i010+c] + (lut[i110+c] - lut[i010+c]) * dr;
                    float c01 = lut[i001+c] + (lut[i101+c] - lut[i001+c]) * dr;
                    float c11 = lut[i011+c] + (lut[i111+c] - lut[i011+c]) * dr;
                    float c0 = c00 + (c10 - c00) * dg;
                    float c1 = c01 + (c11 - c01) * dg;
                    float v = c0 + (c1 - c0) * db;
                    float glv = grow[3*gx + c];
                    v = 255.0f - (255.0f - v) * (255.0f - glv) * (1.0f / 255.0f);
                    col[c] = v;
                }
                float n1 = (hash2((float)x, (float)y) + hash2((float)(x+17), (float)(y+31))) - 1.0f;
                float luma = (col[0] * 0.299f + col[1] * 0.587f + col[2] * 0.114f) * (1.0f / 255.0f);
                float wt = 1.35f - luma * 1.5f;
                if (wt < 0.15f) wt = 0.15f; else if (wt > 1.0f) wt = 1.0f;
                float gdelta = n1 * grain_amp * wt;
                for (int c = 0; c < 3; c++) {
                    int iv = (int)(col[c] + gdelta + 0.5f);
                    if (iv < 0) iv = 0; else if (iv > 255) iv = 255;
                    dst[3*x + c] = (uint8_t)iv;
                }
            }
        }
        double dt = now_ms() - t0;
        printf("rep=%d ms=%.1f checksum=%u\n", rep, dt, (unsigned)out[1000] + out[npix]);
    }
    free(img); free(out); free(lut); free(glow);
    return 0;
}
"""
    with tempfile.TemporaryDirectory(prefix="fb_cbench_") as td:
        c_file = Path(td) / "lut_bench.c"
        bin_file = Path(td) / "lut_bench"
        img_file = Path(td) / "img.raw"
        lut_file = Path(td) / "lut.raw"
        c_file.write_text(c_src, encoding="utf-8")
        img_file.write_bytes(sample_rgb_bytes)
        lut_file.write_bytes(data)
        subprocess.run(["gcc", "-O3", "-march=armv8-a", "-fopenmp",
                        str(c_file), "-lm", "-o", str(bin_file)], check=True)
        out = {}
        for threads in (1, 4):
            r = subprocess.run([str(bin_file), str(size), str(threads),
                                str(img_file), str(lut_file)],
                               capture_output=True, text=True, check=True)
            vals = []
            for ln in r.stdout.splitlines():
                if "ms=" in ln:
                    vals.append(float(ln.split("ms=")[1].split()[0]))
            out[f"{threads}T_lut{size}"] = {
                "warmup_ms": vals[0],
                "steady_med_ms": round(med(vals[1:]), 1),
                "all_ms": vals,
            }
        return out


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--worker":
        run_worker_process()
        return

    phase = "all"
    if len(sys.argv) > 2 and sys.argv[1] == "--phase":
        phase = sys.argv[2]

    import numpy as np
    from PIL import Image
    from picamera2 import MappedArray

    spec = importlib.util.spec_from_file_location("fb", FILMBOX_PATH)
    fb = importlib.util.module_from_spec(spec)
    sys.modules["fb"] = fb
    spec.loader.exec_module(fb)

    REPS = int(os.environ.get("BENCH_REPS", "5"))
    OUT_DIR = Path.home() / "Pictures" / "FilmBox" / ".bench_3_2"
    if OUT_DIR.exists():
        shutil.rmtree(OUT_DIR)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    LUT_13 = fb.LUT_DIR / "fuji_classic_chrome.cube"
    LUT_33 = fb.LUT_DIR / "look_classic_neg.cube"
    CF2 = fb.COLOUR_FIX_PRESETS[2]

    results = {"meta": {"reps": REPS, "phase": phase}}
    print(f"=== FilmBox §3.2 Alternative Pipeline Benchmark (phase={phase}, REPS={REPS}) ===")
    print(f"Initial mem: avail={fb.available_mb()}MB cma={fb.cma_free_mb()}MB {fb._proc_mem_str()}")

    # -----------------------------------------------------------------
    # Phase: ipc (camera OFF so full RAM available)
    # -----------------------------------------------------------------
    if phase in ("all", "ipc"):
        worker = BenchWorker()
        print(f"Worker ready: spawn={worker.spawn_ms}ms msg={worker.ready_msg}")
        results["worker_init_ipc"] = {"spawn_ms": worker.spawn_ms, **worker.ready_msg}
        print("\n=== Test 1: IPC Transport Comparison (8 MP 24.2 MB, camera OFF) ===")
        photos = sorted((Path.home() / "Pictures" / "FilmBox" / "Photos").glob("*_8mp.jpg"))
        sample_img = Image.open(photos[-1]).convert("RGB")
        sample_bytes = sample_img.tobytes()

        shm_rgb = shared_memory.SharedMemory(create=True, size=RAW_RGB_BYTES)
        shm_rgb.buf[:RAW_RGB_BYTES] = sample_bytes

        ipc_results = {}
        for mode in ("raw_mv", "frombuffer", "frombytes"):
            vals = []
            for _ in range(REPS):
                t0 = time.monotonic()
                resp = worker.call({"cmd": "ipc_shm", "shm_name": shm_rgb.name, "mode": mode})
                vals.append({"rtt_ms": ms(time.monotonic() - t0), "worker_ms": resp["worker_ms"]})
            ipc_results[f"shm_{mode}"] = vals
            print(f"  shm_{mode:10s}: rtt_med={med([v['rtt_ms'] for v in vals]):6.1f}ms "
                  f"worker_med={med([v['worker_ms'] for v in vals]):6.1f}ms")

        shm_rgb.close()
        shm_rgb.unlink()
        gc.collect()

        sock_path = "/tmp/fb_ipc_bench.sock"
        for fmt in ("raw", "bmp", "png"):
            reps_s = 3 if fmt in ("bmp", "png") else REPS
            vals = []
            for _ in range(reps_s):
                t0 = time.monotonic()
                if fmt == "raw":
                    payload = sample_bytes
                    t_enc = 0.0
                elif fmt == "bmp":
                    buf = io.BytesIO()
                    sample_img.save(buf, format="BMP")
                    payload = buf.getvalue()
                    del buf
                    t_enc = time.monotonic() - t0
                elif fmt == "png":
                    buf = io.BytesIO()
                    sample_img.save(buf, format="PNG", compress_level=1)
                    payload = buf.getvalue()
                    del buf
                    t_enc = time.monotonic() - t0
                worker.send({"cmd": "ipc_sock", "sock_path": sock_path,
                             "fmt": fmt, "nbytes": len(payload)})
                ev = worker.recv()
                assert ev["event"] == "listening"
                cli = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                cli.connect(sock_path)
                cli.sendall(payload)
                cli.shutdown(socket.SHUT_WR)
                cli.close()
                nbytes = len(payload)
                if fmt != "raw":
                    del payload
                resp = worker.recv()
                t_tot = time.monotonic() - t0
                vals.append({
                    "enc_ms": ms(t_enc),
                    "total_ms": ms(t_tot),
                    "worker_recv_ms": resp["recv_ms"],
                    "worker_dec_ms": resp["dec_ms"],
                    "payload_kb": round(nbytes / 1024.0, 1),
                })
            ipc_results[f"sock_{fmt}"] = vals
            print(f"  sock_{fmt:9s}: tot_med={med([v['total_ms'] for v in vals]):6.1f}ms "
                  f"(enc={med([v['enc_ms'] for v in vals]):6.1f} recv={med([v['worker_recv_ms'] for v in vals]):5.1f} "
                  f"dec={med([v['worker_dec_ms'] for v in vals]):5.1f} {vals[0]['payload_kb']}KB)")
        try:
            os.unlink(sock_path)
        except OSError:
            pass
        del sample_img, sample_bytes
        worker.close()
        gc.collect()
        results["ipc"] = ipc_results

    # -----------------------------------------------------------------
    # Phase: pipelines (Tests 2, 3, 4: clean production RAM state)
    # -----------------------------------------------------------------
    if phase in ("all", "pipelines"):
        worker = BenchWorker()
        print(f"\nWorker ready: spawn={worker.spawn_ms}ms msg={worker.ready_msg}")
        results["worker_init"] = {"spawn_ms": worker.spawn_ms, **worker.ready_msg}

        stream = fb.CameraStream(rotation=180, fps=25)
        stream.start()
        time.sleep(1.0)
        print(f"Camera started: avail={fb.available_mb()}MB cma={fb.cma_free_mb()}MB")

        # Reusable 32 MB shared memory slot (holds either 24.2 MB RGB or 32.3 MB RGBX)
        shm = shared_memory.SharedMemory(create=True, size=RAW_RGBA_BYTES)
        shm_rgb_arr = np.ndarray((H, W, 3), dtype=np.uint8, buffer=shm.buf[:RAW_RGB_BYTES])
        shm_rgba_arr = np.ndarray((H, W, 4), dtype=np.uint8, buffer=shm.buf[:RAW_RGBA_BYTES])

        def capture_to_shm(fmt="BGR888", pause_only=False):
            """Capture 8 MP directly into /dev/shm (BGR888=RGB, XBGR8888=RGBX)."""
            stream.camlock.acquire()
            try:
                picam = stream.picam
                cfg = picam.create_still_configuration(
                    main={"size": (W, H), "format": fmt},
                    sensor={"output_size": (W, H), "bit_depth": 10},
                    buffer_count=1,
                    transform=stream._transform(),
                )
                t_sw0 = time.monotonic()
                picam.stop()
                picam.configure(cfg)
                picam.start()
                picam.set_controls({"ScalerCrop": (0, 0, W, H)})
                t_sw = time.monotonic() - t_sw0

                t_ae0 = time.monotonic()
                fb._wait_for_exposure(picam)
                t_ae = time.monotonic() - t_ae0

                t_req0 = time.monotonic()
                req = picam.capture_request()
                t_req = time.monotonic() - t_req0
                try:
                    t_cpy0 = time.monotonic()
                    with MappedArray(req, "main") as m:
                        dst = shm_rgba_arr if fmt == "XBGR8888" else shm_rgb_arr
                        np.copyto(dst, m.array)
                    t_cpy = time.monotonic() - t_cpy0
                finally:
                    req.release()

                t_back0 = time.monotonic()
                if pause_only:
                    picam.stop()
                else:
                    picam.stop()
                    picam.configure(stream.video_config)
                    picam.start()
                    stream._apply_crop()
                t_back = time.monotonic() - t_back0
            except Exception:
                stream.camlock.release()
                raise
            if not pause_only:
                stream.camlock.release()

            return {
                "mode_to_still_ms": ms(t_sw),
                "ae_wait_ms": ms(t_ae),
                "capture_req_ms": ms(t_req),
                "shm_copy_ms": ms(t_cpy),
                "post_cap_ms": ms(t_back),
                "capture_total_ms": ms(t_sw + t_ae + t_req + t_cpy + t_back),
            }

        def resume_from_pause():
            t0 = time.monotonic()
            try:
                picam = stream.picam
                picam.configure(stream.video_config)
                picam.start()
                stream._apply_crop()
            finally:
                stream.camlock.release()
            return ms(time.monotonic() - t0)

        # Warmup A & B on a single captured frame
        print("\n--- Warmup A & B ---")
        capture_to_shm(fmt="BGR888", pause_only=True)
        worker.call({"cmd": "render_a", "shm_name": shm.name, "cube": str(LUT_13),
                     "out_path": str(OUT_DIR / "eq_a.jpg"), "colour_fix": list(CF2)})
        resume_from_pause()
        capture_to_shm(fmt="XBGR8888", pause_only=True)
        worker.call({"cmd": "render_b_inplace", "shm_name": shm.name, "cube": str(LUT_13),
                     "out_path": str(OUT_DIR / "eq_b.jpg"), "colour_fix": list(CF2), "subsamp": 1})
        resume_from_pause()
        print(f"Warmup done: avail={fb.available_mb()}MB cma={fb.cma_free_mb()}MB")

        # 2. Pipeline A1: No double-JPEG, shipped GpuFilm, shipped stream.stop/start
        print(f"\n=== Test 2: Pipeline A1 (No-double-JPEG, shipped GpuFilm + stream stop/start, {REPS} reps) ===")
        a1_rows = []
        for i in range(REPS):
            cap = capture_to_shm(fmt="BGR888", pause_only=False)
            t_st0 = time.monotonic()
            stream.stop()
            t_st = ms(time.monotonic() - t_st0)

            t_w0 = time.monotonic()
            resp = worker.call({"cmd": "render_a", "shm_name": shm.name, "cube": str(LUT_13),
                                "out_path": str(OUT_DIR / f"a1_{i}.jpg"), "colour_fix": list(CF2)})
            t_w = ms(time.monotonic() - t_w0)

            t_rs0 = time.monotonic()
            stream.start()
            t_rs = ms(time.monotonic() - t_rs0)
            time.sleep(0.3)

            row = {
                **cap,
                "stream_stop_ms": t_st,
                "ipc_plus_worker_ms": t_w,
                **{k: v for k, v in resp.items() if k != "event"},
                "stream_restart_ms": t_rs,
                "shutter_to_saved_ms": round(cap["capture_total_ms"] + t_st + t_w, 1),
                "shutter_to_live_ms": round(cap["capture_total_ms"] + t_st + t_w + t_rs, 1),
                "avail_mb": fb.available_mb(),
                "cma_mb": fb.cma_free_mb(),
            }
            a1_rows.append(row)
            print(f"  rep {i+1}: cap={row['capture_total_ms']:6.1f} (req={row['capture_req_ms']:5.1f} cpy={row['shm_copy_ms']:5.1f}) "
                  f"stop={t_st:5.1f} worker={t_w:6.1f} (load={row['load_shm_ms']:4.1f} gpu={row['gpu_ms']:6.1f} save={row['save_ms']:5.1f}) "
                  f"| saved={row['shutter_to_saved_ms']:6.1f} live={row['shutter_to_live_ms']:6.1f} avail={row['avail_mb']}MB cma={row['cma_mb']}MB")
        results["pipeline_A1"] = a1_rows

        # 3. Pipeline A2: No double-JPEG + camera pause (no Picamera2 teardown/reopen)
        print(f"\n=== Test 3: Pipeline A2 (No-double-JPEG + pause camera, shipped GpuFilm, {REPS} reps) ===")
        a2_rows = []
        for i in range(REPS):
            cap = capture_to_shm(fmt="BGR888", pause_only=True)
            t_w0 = time.monotonic()
            resp = worker.call({"cmd": "render_a", "shm_name": shm.name, "cube": str(LUT_13),
                                "out_path": str(OUT_DIR / f"a2_{i}.jpg"), "colour_fix": list(CF2)})
            t_w = ms(time.monotonic() - t_w0)
            t_res = resume_from_pause()
            time.sleep(0.3)

            row = {
                **cap,
                "ipc_plus_worker_ms": t_w,
                **{k: v for k, v in resp.items() if k != "event"},
                "resume_prev_ms": t_res,
                "shutter_to_saved_ms": round(cap["capture_total_ms"] + t_w, 1),
                "shutter_to_live_ms": round(cap["capture_total_ms"] + t_w + t_res, 1),
                "avail_mb": fb.available_mb(),
                "cma_mb": fb.cma_free_mb(),
            }
            a2_rows.append(row)
            print(f"  rep {i+1}: cap={row['capture_total_ms']:6.1f} worker={t_w:6.1f} "
                  f"(load={row['load_shm_ms']:4.1f} gpu={row['gpu_ms']:6.1f} save={row['save_ms']:5.1f}) "
                  f"resume={t_res:5.1f} | saved={row['shutter_to_saved_ms']:6.1f} live={row['shutter_to_live_ms']:6.1f} "
                  f"avail={row['avail_mb']}MB cma={row['cma_mb']}MB")
        results["pipeline_A2"] = a2_rows

        # 4. Pipeline B (IN-PLACE single 32 MB XBGR8888 shm + fast glow + libturbojpeg RGBA)
        for tag, lut_p, subsamp in [
            ("pipeline_B_lut13_422", LUT_13, 1),
            ("pipeline_B_lut33_422", LUT_33, 1),
            ("pipeline_B_lut13_420", LUT_13, 2),
        ]:
            print(f"\n=== Test 4: {tag} ({lut_p.name}, subsamp={subsamp}, {REPS} reps) ===")
            capture_to_shm(fmt="XBGR8888", pause_only=True)
            worker.call({"cmd": "render_b_inplace", "shm_name": shm.name, "cube": str(lut_p),
                         "out_path": str(OUT_DIR / f"warm_{tag}.jpg"), "colour_fix": list(CF2), "subsamp": subsamp})
            resume_from_pause()
            b_rows = []
            for i in range(REPS):
                cap = capture_to_shm(fmt="XBGR8888", pause_only=True)
                t_w0 = time.monotonic()
                resp = worker.call({"cmd": "render_b_inplace", "shm_name": shm.name, "cube": str(lut_p),
                                    "out_path": str(OUT_DIR / f"{tag}_{i}.jpg"),
                                    "colour_fix": list(CF2), "subsamp": subsamp})
                t_w = ms(time.monotonic() - t_w0)
                t_res = resume_from_pause()
                time.sleep(0.3)

                row = {
                    **cap,
                    "ipc_plus_worker_ms": t_w,
                    **{k: v for k, v in resp.items() if k != "event"},
                    "resume_prev_ms": t_res,
                    "shutter_to_saved_ms": round(cap["capture_total_ms"] + t_w, 1),
                    "shutter_to_live_ms": round(cap["capture_total_ms"] + t_w + t_res, 1),
                    "avail_mb": fb.available_mb(),
                    "cma_mb": fb.cma_free_mb(),
                }
                b_rows.append(row)
                print(f"  rep {i+1}: cap={row['capture_total_ms']:6.1f} (req={row['capture_req_ms']:5.1f} cpy={row['shm_copy_ms']:5.1f}) "
                      f"glow={row['glow_ms']:4.1f} pack={row['t2_pack_ms']:4.1f} glUp={row['t2_gl_texsub_ms']:5.1f} "
                      f"draw+rd={row['t3_draw_ms']+row['t3_readpixels_ms']:5.1f} unp={row['t3_unpack_ms']:4.1f} "
                      f"tj={row['t4_tj_enc_ms']:5.1f} wr={row['t4_write_ms']:4.1f} | "
                      f"worker={t_w:6.1f} saved={row['shutter_to_saved_ms']:6.1f} live={row['shutter_to_live_ms']:6.1f} "
                      f"avail={row['avail_mb']}MB cma={row['cma_mb']}MB")
            results[tag] = b_rows

        stream.stop()

        # Pixel-equivalence check on identical frame (now that camera is OFF!)
        print("\n--- Pixel-Equivalence Check (A vs B_inplace on same photo, camera OFF) ---")
        photos = sorted((Path.home() / "Pictures" / "FilmBox" / "Photos").glob("*_8mp.jpg"))
        im0 = Image.open(photos[-1]).convert("RGB")
        shm_rgb_arr[:] = np.asarray(im0)
        worker.call({"cmd": "render_a", "shm_name": shm.name, "cube": str(LUT_13),
                     "out_path": str(OUT_DIR / "diff_a.jpg"), "colour_fix": list(CF2)})
        shm_rgba_arr[:, :, :3] = np.asarray(im0)
        shm_rgba_arr[:, :, 3] = 255
        del im0
        worker.call({"cmd": "render_b_inplace", "shm_name": shm.name, "cube": str(LUT_13),
                     "out_path": str(OUT_DIR / "diff_b.jpg"), "colour_fix": list(CF2), "subsamp": 1})
        worker.close()
        del shm_rgb_arr, shm_rgba_arr
        shm.close()
        shm.unlink()
        gc.collect()

        # Band-by-band diff so we never allocate two 48 MB int16 arrays at once
        im_a = Image.open(OUT_DIR / "diff_a.jpg").convert("RGB")
        im_b = Image.open(OUT_DIR / "diff_b.jpg").convert("RGB")
        s_abs = 0.0
        n_vals = 0
        mx = 0
        for y in range(0, H, 512):
            y1 = min(H, y + 512)
            a = np.asarray(im_a.crop((0, y, W, y1)), dtype=np.int16)
            b = np.asarray(im_b.crop((0, y, W, y1)), dtype=np.int16)
            d = np.abs(a - b)
            s_abs += float(d.sum())
            n_vals += d.size
            mx = max(mx, int(d.max()))
        del im_a, im_b
        mean_d = s_abs / max(1, n_vals)
        print(f"Pixel diff A vs B_inplace (8MP): mean={mean_d:.2f}/255 max={mx}")
        results["pixel_diff_A_vs_B"] = {"mean": round(mean_d, 3), "max": mx}

        print("\n================ §3.2 MEDIAN SUMMARY ================")
        for key in ("pipeline_A1", "pipeline_A2", "pipeline_B_lut13_422", "pipeline_B_lut33_422", "pipeline_B_lut13_420"):
            rows = results[key]
            print(f"  {key:22s}: cap={med([r['capture_total_ms'] for r in rows]):6.1f}ms "
                  f"worker={med([r['ipc_plus_worker_ms'] for r in rows]):6.1f}ms "
                  f"shutter->saved={med([r['shutter_to_saved_ms'] for r in rows]):6.1f}ms "
                  f"shutter->live={med([r['shutter_to_live_ms'] for r in rows]):6.1f}ms")

    # -----------------------------------------------------------------
    # Phase: cbench (Native 4-core C OpenMP micro-benchmark)
    # -----------------------------------------------------------------
    if phase in ("all", "cbench"):
        print("\n=== Test 5: Native C (gcc -O3 -fopenmp) 8 MP 3D LUT + halation + grain ===")
        photos = sorted((Path.home() / "Pictures" / "FilmBox" / "Photos").glob("*_8mp.jpg"))
        sample_bytes = Image.open(photos[-1]).convert("RGB").tobytes()
        c_bench = {}
        for lut_p in (LUT_13, LUT_33):
            r = run_native_c_cpu_bench(sample_bytes, lut_p)
            c_bench[lut_p.name] = r
            print(f"  {lut_p.name}: {r}")
        results["native_c_cpu_lut"] = c_bench
        del sample_bytes

    json_path = Path(f"/tmp/bench_3_2_{phase}_results.json")
    json_path.write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\nJSON saved to {json_path}")
    shutil.rmtree(OUT_DIR, ignore_errors=True)


if __name__ == "__main__":
    main()
