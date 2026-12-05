#!/usr/bin/env python3
"""Study §3.1: 5-stage pipeline breakdown for FilmBox (8 MP, LUT & NORMAL).

Measures the exact shipped FilmBox pipeline without modifying /usr/lib/filmbox/filmbox.py:
  t0: capture_file()                       -> encode + write (plus mode switch & AE)
  t1: Image.open(...).convert("RGB")       -> decode
  t2: texture upload (crop+tobytes, glTexSubImage2D)
  t3: draw + glReadPixels (+ PIL RGBA->RGB unpack & paste)
  t4: _atomic_save_image(...)              -> encode + write

Also runs:
  - GPU sync micro-probe (glFinish after upload & draw) to separate QPU shader vs readback
  - capture_file internal split (capture_request vs simplejpeg encode vs disk write)
  - Shipped GpuWorker subprocess verification (logs directly to camera.log)
  - NORMAL with colour_fix=0 and colour_fix=2 (device default)

Run on Cardputer Zero (stop FilmBox UI first):
  python3 tools/bench_study_3_1.py
"""
import ctypes
import gc
import importlib.util
import json
import os
import shutil
import statistics
import sys
import time
from pathlib import Path

from PIL import Image

FILMBOX_PATH = os.environ.get("FILMBOX_PY", "/usr/lib/filmbox/filmbox.py")
spec = importlib.util.spec_from_file_location("fb", FILMBOX_PATH)
fb = importlib.util.module_from_spec(spec)
sys.modules["fb"] = fb
spec.loader.exec_module(fb)

REPS = int(os.environ.get("BENCH_REPS", "5"))
OUT_DIR = Path.home() / "Pictures" / "FilmBox" / ".bench_3_1"
LUT_13 = fb.LUT_DIR / "fuji_classic_chrome.cube"
LUT_33 = fb.LUT_DIR / "look_classic_neg.cube"


def ms(sec):
    return round(sec * 1000.0, 1)


def med(vals):
    return statistics.median(vals)


def fmt_stats(vals):
    return (f"med={med(vals):6.1f}ms  mean={statistics.mean(vals):6.1f}ms  "
            f"min={min(vals):6.1f}  max={max(vals):6.1f}  "
            f"all={[round(v, 1) for v in vals]}")


def mem_info():
    return f"avail={fb.available_mb()}MB cma={fb.cma_free_mb()}MB {fb._proc_mem_str()}"


def instrumented_gpu_apply(gpu, image, cube_path, colour_fix=fb.COLOUR_FIX_NONE,
                           use_gl_finish=False):
    """Exact mirror of GpuFilm.apply + _render_tiles with fine-grained monotonic timers."""
    t_all0 = time.monotonic()
    rgb = image if image.mode == "RGB" else image.convert("RGB")
    w, h = rgb.size
    cf = fb._normalize_colour_fix(colour_fix)

    t_glow0 = time.monotonic()
    mono = fb.is_monochrome_cube(cube_path)
    sw, sh = max(1, w // 4), max(1, h // 4)
    small = rgb.resize((sw, sh), Image.Resampling.BOX)
    if fb._colour_fix_active(cf):
        small = fb._fix_magenta_band(small, cf)
    small_graded = small.filter(fb.load_cube_lut(str(cube_path)))
    del small
    glow = fb.build_glow(small_graded, monochrome=mono)
    del small_graded
    t_glow = time.monotonic() - t_glow0

    gl = gpu.gl
    if use_gl_finish and not hasattr(gl, "_fb_finish_set"):
        gl.glFinish.argtypes = []
        gl._fb_finish_set = True

    t_setup0 = time.monotonic()
    gpu._make_current()
    try:
        gpu._upload_lut(str(cube_path))
        gpu._upload_glow(glow)
        tile = gpu.tile
        bw, bh = rgb.size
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
        gl.glUniform2f(gpu.uniforms["imgSize"], ctypes.c_float(w), ctypes.c_float(h))
        gl.glBindFramebuffer(fb.GL_FBO, gpu.fb)
        gl.glActiveTexture(fb.GL_TEXTURE0)
        gl.glBindTexture(fb.GL_TEX2D, gpu.src_tex)
        gl.glPixelStorei(0x0CF5, 1)
        out = rgb  # inplace=True, exact match to GpuFilm.apply
        buf = ctypes.create_string_buffer(tile * tile * 4)
        t_setup = time.monotonic() - t_setup0

        t_crop = 0.0
        t_upload = 0.0
        t_draw = 0.0
        t_read = 0.0
        t_unpack = 0.0
        tiles = 0

        for y in range(0, bh, tile):
            rows = min(tile, bh - y)
            for x in range(0, bw, tile):
                cols = min(tile, bw - x)
                tiles += 1

                ta = time.monotonic()
                raw = rgb.crop((x, y, x + cols, y + rows)).tobytes()
                tb = time.monotonic()
                gl.glTexSubImage2D(fb.GL_TEX2D, 0, 0, 0, cols, rows, fb.GL_RGB,
                                   fb.GL_UBYTE, ctypes.c_char_p(raw))
                if use_gl_finish:
                    gl.glFinish()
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
                if use_gl_finish:
                    gl.glFinish()
                td = time.monotonic()
                gl.glReadPixels(0, 0, cols, rows, fb.GL_RGBA, fb.GL_UBYTE, buf)
                te = time.monotonic()
                part = Image.frombytes("RGBA", (cols, rows),
                                       buf.raw[:cols * rows * 4]).convert("RGB")
                out.paste(part, (x, y))
                tf = time.monotonic()

                t_crop += tb - ta
                t_upload += tc - tb
                t_draw += td - tc
                t_read += te - td
                t_unpack += tf - te
    finally:
        gpu._glow_ref = None
        gpu._release_current()

    t_all = time.monotonic() - t_all0
    return out, {
        "tiles": tiles,
        "gpu_total_ms": ms(t_all),
        "glow_ms": ms(t_glow),
        "setup_ms": ms(t_setup),
        "t2_crop_tobytes_ms": ms(t_crop),
        "t2_gl_texsub_ms": ms(t_upload),
        "t2_total_ms": ms(t_crop + t_upload),
        "t3_gl_draw_ms": ms(t_draw),
        "t3_gl_readpixels_ms": ms(t_read),
        "t3_pil_unpack_paste_ms": ms(t_unpack),
        "t3_total_ms": ms(t_draw + t_read + t_unpack),
    }


def timed_capture_once(stream, path):
    """Exact mirror of CameraStream._capture_once for 8MP zoom=1x with stage timers."""
    with stream.camlock:
        picam = stream.picam
        config = stream._still_config(fb.SENSOR_SIZE, sensor_size=fb.SENSOR_SIZE)
        t_sw0 = time.monotonic()
        picam.stop()
        picam.configure(config)
        picam.start()
        picam.set_controls({"ScalerCrop": (0, 0) + tuple(fb.SENSOR_SIZE)})
        t_sw = time.monotonic() - t_sw0

        t_ae0 = time.monotonic()
        fb._wait_for_exposure(picam)
        t_ae = time.monotonic() - t_ae0

        t0_start = time.monotonic()
        picam.capture_file(str(path))
        t0 = time.monotonic() - t0_start

        t_back0 = time.monotonic()
        picam.stop()
        picam.configure(stream.video_config)
        picam.start()
        stream._apply_crop()
        t_back = time.monotonic() - t_back0

    return {
        "mode_to_still_ms": ms(t_sw),
        "ae_wait_ms": ms(t_ae),
        "t0_capture_file_ms": ms(t0),
        "mode_to_prev_ms": ms(t_back),
        "capture_total_ms": ms(t_sw + t_ae + t0 + t_back),
        "jpg_kb": round(Path(path).stat().st_size / 1024.0, 1),
    }


def split_capture_file(stream, out_sd, out_tmp):
    """Break down capture_file() into capture_request vs simplejpeg encode vs write."""
    import simplejpeg
    from picamera2 import MappedArray

    with stream.camlock:
        picam = stream.picam
        config = stream._still_config(fb.SENSOR_SIZE, sensor_size=fb.SENSOR_SIZE)
        picam.stop()
        picam.configure(config)
        picam.start()
        picam.set_controls({"ScalerCrop": (0, 0) + tuple(fb.SENSOR_SIZE)})
        fb._wait_for_exposure(picam)

        t_req0 = time.monotonic()
        req = picam.capture_request()
        t_req = time.monotonic() - t_req0
        try:
            t_enc0 = time.monotonic()
            with MappedArray(req, "main") as m:
                jpg_bytes = simplejpeg.encode_jpeg(m.array, 90, "BGR", "420")
            t_enc = time.monotonic() - t_enc0
            t_exif0 = time.monotonic()
            exif = picam.helpers._prepare_exif(req.get_metadata(), None)
            t_exif = time.monotonic() - t_exif0
        finally:
            req.release()

        t_wsd0 = time.monotonic()
        with open(out_sd, "wb") as f:
            if exif:
                f.write(jpg_bytes[:2] + bytes.fromhex("ffe1") +
                        (len(exif) + 2).to_bytes(2, "big") + exif + jpg_bytes[2:])
            else:
                f.write(jpg_bytes)
        t_wsd = time.monotonic() - t_wsd0

        t_wfsync0 = time.monotonic()
        with open(out_sd, "wb") as f:
            f.write(jpg_bytes)
            f.flush()
            os.fsync(f.fileno())
        t_wfsync = time.monotonic() - t_wfsync0

        t_wtmp0 = time.monotonic()
        with open(out_tmp, "wb") as f:
            f.write(jpg_bytes)
        t_wtmp = time.monotonic() - t_wtmp0

        picam.stop()
        picam.configure(stream.video_config)
        picam.start()
        stream._apply_crop()

    return {
        "capture_request_ms": ms(t_req),
        "simplejpeg_enc_q90_420_ms": ms(t_enc),
        "exif_prep_ms": ms(t_exif),
        "write_sd_buffered_ms": ms(t_wsd),
        "write_sd_fsync_ms": ms(t_wfsync),
        "write_tmpfs_ms": ms(t_wtmp),
        "jpg_kb": round(len(jpg_bytes) / 1024.0, 1),
    }


def main():
    if OUT_DIR.exists():
        shutil.rmtree(OUT_DIR)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    results = {"meta": {"reps": REPS, "lut13": LUT_13.name, "lut33": LUT_33.name}}

    print(f"=== FilmBox §3.1 Pipeline Breakdown (REPS={REPS}) ===")
    print(f"Initial mem: {mem_info()}")

    # Create GpuFilm on main thread BEFORE starting threads (Mesa/vc4 rule #2)
    t_ginit0 = time.monotonic()
    gpu = fb.GpuFilm()
    t_ginit = time.monotonic() - t_ginit0
    print(f"GpuFilm init: {ms(t_ginit)}ms renderer='{gpu.renderer}' maxt={gpu.maxt} tile={gpu.tile} | {mem_info()}")
    results["meta"]["gpu_init_ms"] = ms(t_ginit)
    results["meta"]["renderer"] = gpu.renderer
    results["meta"]["maxt"] = gpu.maxt
    results["meta"]["tile"] = gpu.tile

    stream = fb.CameraStream(rotation=180, fps=25)
    t_s0 = time.monotonic()
    stream.start()
    print(f"CameraStream.start(): {ms(time.monotonic() - t_s0)}ms | {mem_info()}")
    time.sleep(1.0)

    # -----------------------------------------------------------------
    # 0. Warmup shot (1x LUT, discarded from medians so LUT/page cache warm)
    # -----------------------------------------------------------------
    print("\n--- Warmup shot ---")
    w_src = OUT_DIR / "warmup_8mp.jpg"
    w_cap = timed_capture_once(stream, w_src)
    stream.stop()
    w_img = Image.open(w_src).convert("RGB")
    w_out, w_gpu = instrumented_gpu_apply(gpu, w_img, LUT_13, colour_fix=fb.COLOUR_FIX_PRESETS[2])
    fb._atomic_save_image(w_out, OUT_DIR / "warmup_lut.jpg", "JPEG", quality=93, subsampling=1)
    del w_img, w_out
    gc.collect()
    stream.start()
    time.sleep(0.5)
    print(f"Warmup: cap={w_cap['capture_total_ms']}ms t0={w_cap['t0_capture_file_ms']}ms "
          f"gpu={w_gpu['gpu_total_ms']}ms | {mem_info()}")

    # -----------------------------------------------------------------
    # 1. LUT 13^3 (fuji_classic_chrome.cube, colour_fix=2) - 5 reps
    # -----------------------------------------------------------------
    for label, lut_path, cf in [
        ("LUT_13_cf2", LUT_13, fb.COLOUR_FIX_PRESETS[2]),
        ("LUT_33_cf2", LUT_33, fb.COLOUR_FIX_PRESETS[2]),
    ]:
        print(f"\n=== Suite A: {label} ({lut_path.name}, 3280x2464, {REPS} reps) ===")
        rows = []
        for i in range(REPS):
            src = OUT_DIR / f"{label}_{i}_8mp.jpg"
            dst = OUT_DIR / f"{label}_{i}_lut.jpg"

            cap = timed_capture_once(stream, src)

            t_st0 = time.monotonic()
            stream.stop()
            t_st = time.monotonic() - t_st0
            gc.collect()

            t1_0 = time.monotonic()
            with Image.open(src) as h:
                img = h.convert("RGB")
            t1 = time.monotonic() - t1_0

            out_img, g = instrumented_gpu_apply(gpu, img, lut_path, colour_fix=cf,
                                                use_gl_finish=False)

            t4_0 = time.monotonic()
            fb._atomic_save_image(out_img, dst, "JPEG", quality=93, subsampling=1)
            t4 = time.monotonic() - t4_0
            out_kb = round(dst.stat().st_size / 1024.0, 1)

            del img, out_img
            fb.reclaim_memory()

            t_rs0 = time.monotonic()
            stream.start()
            t_rs = time.monotonic() - t_rs0
            time.sleep(0.3)

            row = {
                **cap,
                "stream_stop_ms": ms(t_st),
                "t1_decode_ms": ms(t1),
                **g,
                "t4_save_ms": ms(t4),
                "out_kb": out_kb,
                "stream_restart_ms": ms(t_rs),
                "five_stage_sum_ms": round(cap["t0_capture_file_ms"] + ms(t1) +
                                           g["t2_total_ms"] + g["t3_total_ms"] + ms(t4), 1),
                "render_wall_ms": round(ms(t1) + g["gpu_total_ms"] + ms(t4), 1),
                "shutter_to_saved_ms": round(cap["capture_total_ms"] + ms(t_st) +
                                             ms(t1) + g["gpu_total_ms"] + ms(t4), 1),
                "shutter_to_live_ms": round(cap["capture_total_ms"] + ms(t_st) +
                                            ms(t1) + g["gpu_total_ms"] + ms(t4) + ms(t_rs), 1),
            }
            rows.append(row)
            print(f"  rep {i+1}: t0={row['t0_capture_file_ms']:6.1f} t1={row['t1_decode_ms']:5.1f} "
                  f"glow={row['glow_ms']:5.1f} t2={row['t2_total_ms']:5.1f} "
                  f"(crop={row['t2_crop_tobytes_ms']:5.1f} gl={row['t2_gl_texsub_ms']:5.1f}) "
                  f"t3={row['t3_total_ms']:6.1f} (draw={row['t3_gl_draw_ms']:4.1f} "
                  f"read={row['t3_gl_readpixels_ms']:6.1f} pil={row['t3_pil_unpack_paste_ms']:5.1f}) "
                  f"t4={row['t4_save_ms']:5.1f} | render={row['render_wall_ms']:6.1f} "
                  f"shutter->saved={row['shutter_to_saved_ms']:6.1f} | {mem_info()}")
        results[label] = rows

    # -----------------------------------------------------------------
    # 2. NORMAL (colour_fix=0 and colour_fix=2) - 5 reps each
    # -----------------------------------------------------------------
    for label, cf in [
        ("NORMAL_cf0", fb.COLOUR_FIX_NONE),
        ("NORMAL_cf2", fb.COLOUR_FIX_PRESETS[2]),
    ]:
        print(f"\n=== Suite B: {label} (3280x2464, {REPS} reps) ===")
        rows = []
        for i in range(REPS):
            src = OUT_DIR / f"{label}_{i}_8mp.jpg"
            cap = timed_capture_once(stream, src)
            t1 = t_cf = t4 = 0.0
            if fb._colour_fix_active(cf):
                t1_0 = time.monotonic()
                with Image.open(src) as h:
                    rgb = h.convert("RGB")
                t1 = time.monotonic() - t1_0
                t_cf0 = time.monotonic()
                fb._fix_magenta(rgb, cf)
                t_cf = time.monotonic() - t_cf0
                t4_0 = time.monotonic()
                fb._atomic_save_image(rgb, src, "JPEG", quality=93, subsampling=1)
                t4 = time.monotonic() - t4_0
                del rgb
                fb.reclaim_memory()
            row = {
                **cap,
                "t1_decode_ms": ms(t1),
                "t_cf_cpu_ms": ms(t_cf),
                "t2_total_ms": 0.0,
                "t3_total_ms": 0.0,
                "t4_save_ms": ms(t4),
                "shutter_to_saved_ms": round(cap["capture_total_ms"] + ms(t1) + ms(t_cf) + ms(t4), 1),
            }
            rows.append(row)
            print(f"  rep {i+1}: cap_tot={row['capture_total_ms']:6.1f} "
                  f"(sw={row['mode_to_still_ms']:5.1f} ae={row['ae_wait_ms']:5.1f} "
                  f"t0={row['t0_capture_file_ms']:5.1f} back={row['mode_to_prev_ms']:5.1f}) "
                  f"t1={row['t1_decode_ms']:5.1f} cf_cpu={row['t_cf_cpu_ms']:5.1f} "
                  f"t4={row['t4_save_ms']:5.1f} | tot={row['shutter_to_saved_ms']:6.1f}")
            time.sleep(0.3)
        results[label] = rows

    # -----------------------------------------------------------------
    # 3. capture_file() internal split (5 reps)
    # -----------------------------------------------------------------
    print(f"\n=== Suite C: capture_file() internal split ({REPS} reps) ===")
    split_rows = []
    for i in range(REPS):
        srow = split_capture_file(stream, OUT_DIR / f"split_{i}.jpg", Path(f"/tmp/split_{i}.jpg"))
        split_rows.append(srow)
        print(f"  rep {i+1}: req={srow['capture_request_ms']:5.1f} "
              f"simplejpeg={srow['simplejpeg_enc_q90_420_ms']:5.1f} "
              f"exif={srow['exif_prep_ms']:4.1f} "
              f"write_sd={srow['write_sd_buffered_ms']:5.1f} "
              f"fsync_sd={srow['write_sd_fsync_ms']:5.1f} "
              f"write_tmp={srow['write_tmpfs_ms']:4.1f} ({srow['jpg_kb']}KB)")
        try:
            os.unlink(f"/tmp/split_{i}.jpg")
        except OSError:
            pass
    results["capture_file_split"] = split_rows

    # Stop camera before GPU micro-probe & GpuWorker test
    stream.stop()
    gc.collect()

    # -----------------------------------------------------------------
    # 4. GPU Sync Micro-Probe (glFinish after upload & draw) on the last captured 8MP image
    # -----------------------------------------------------------------
    probe_src = OUT_DIR / "LUT_13_cf2_0_8mp.jpg"
    print(f"\n=== Suite D: GPU Sync Micro-Probe (glFinish barriers, 3 reps, {probe_src.name}) ===")
    probe_rows = []
    for i in range(3):
        img = Image.open(probe_src).convert("RGB")
        out_img, g = instrumented_gpu_apply(gpu, img, LUT_13,
                                            colour_fix=fb.COLOUR_FIX_PRESETS[2],
                                            use_gl_finish=True)
        del img, out_img
        gc.collect()
        probe_rows.append(g)
        print(f"  rep {i+1}: total={g['gpu_total_ms']:6.1f} glow={g['glow_ms']:5.1f} "
              f"setup={g['setup_ms']:4.1f} crop={g['t2_crop_tobytes_ms']:5.1f} "
              f"glTexSub+fin={g['t2_gl_texsub_ms']:5.1f} draw+fin={g['t3_gl_draw_ms']:5.1f} "
              f"readPixels={g['t3_gl_readpixels_ms']:5.1f} pil_unpack+paste={g['t3_pil_unpack_paste_ms']:5.1f}")
    results["gpu_sync_probe"] = probe_rows

    # Also test tile=1024 and tile=2048 vs tile=512 (without modifying shipped code)
    print(f"\n=== Suite E: Tile size sensitivity (512 vs 1024, 3 reps) ===")
    tile_results = {}
    for tsz in (512, 1024):
        # Update gpu.tile & reallocate src_tex / dst_tex cleanly
        gl = gpu.gl
        gpu._make_current()
        try:
            gpu.tile = tsz
            gl.glDeleteTextures(1, ctypes.byref(gpu.src_tex))
            gl.glDeleteTextures(1, ctypes.byref(gpu.dst_tex))
            gpu.src_tex, gpu.dst_tex = ctypes.c_uint(), ctypes.c_uint()
            gl.glGenTextures(1, ctypes.byref(gpu.src_tex))
            gl.glGenTextures(1, ctypes.byref(gpu.dst_tex))
            gl.glActiveTexture(fb.GL_TEXTURE0)
            gl.glBindTexture(fb.GL_TEX2D, gpu.src_tex)
            for p, v in ((fb.GL_MIN_F, fb.GL_NEAREST), (fb.GL_MAG_F, fb.GL_NEAREST),
                         (fb.GL_WRAP_S, fb.GL_CLAMP), (fb.GL_WRAP_T, fb.GL_CLAMP)):
                gl.glTexParameteri(fb.GL_TEX2D, p, v)
            gl.glPixelStorei(0x0CF5, 1)
            gl.glTexImage2D(fb.GL_TEX2D, 0, fb.GL_RGB, tsz, tsz, 0, fb.GL_RGB, fb.GL_UBYTE, None)
            gl.glBindTexture(fb.GL_TEX2D, gpu.dst_tex)
            for p, v in ((fb.GL_MIN_F, fb.GL_NEAREST), (fb.GL_MAG_F, fb.GL_NEAREST),
                         (fb.GL_WRAP_S, fb.GL_CLAMP), (fb.GL_WRAP_T, fb.GL_CLAMP)):
                gl.glTexParameteri(fb.GL_TEX2D, p, v)
            gl.glTexImage2D(fb.GL_TEX2D, 0, fb.GL_RGBA, tsz, tsz, 0, fb.GL_RGBA, fb.GL_UBYTE, None)
            gl.glBindFramebuffer(fb.GL_FBO, gpu.fb)
            gl.glFramebufferTexture2D(fb.GL_FBO, fb.GL_COLOR_ATT, fb.GL_TEX2D, gpu.dst_tex, 0)
            assert gl.glCheckFramebufferStatus(fb.GL_FBO) == fb.GL_FBO_OK
        finally:
            gpu._release_current()
        trows = []
        for i in range(3):
            img = Image.open(probe_src).convert("RGB")
            out_img, g = instrumented_gpu_apply(gpu, img, LUT_13,
                                                colour_fix=fb.COLOUR_FIX_PRESETS[2],
                                                use_gl_finish=True)
            del img, out_img
            gc.collect()
            trows.append(g)
        tile_results[str(tsz)] = trows
        print(f"  tile={tsz} ({trows[0]['tiles']} tiles): "
              f"total_med={med([r['gpu_total_ms'] for r in trows]):6.1f}ms "
              f"crop={med([r['t2_crop_tobytes_ms'] for r in trows]):5.1f} "
              f"upload={med([r['t2_gl_texsub_ms'] for r in trows]):5.1f} "
              f"draw={med([r['t3_gl_draw_ms'] for r in trows]):5.1f} "
              f"read={med([r['t3_gl_readpixels_ms'] for r in trows]):5.1f} "
              f"pil={med([r['t3_pil_unpack_paste_ms'] for r in trows]):5.1f}")
    results["tile_sensitivity"] = tile_results

    # -----------------------------------------------------------------
    # 5. Shipped GpuWorker subprocess verification (3 reps -> logs to camera.log)
    # -----------------------------------------------------------------
    print(f"\n=== Suite F: Shipped GpuWorker subprocess (3 reps, logs to camera.log) ===")
    try:
        gpu._make_current()
        gpu.gl.glDeleteTextures(1, ctypes.byref(gpu.src_tex))
        gpu.gl.glDeleteTextures(1, ctypes.byref(gpu.dst_tex))
        if gpu.lut_tex is not None:
            gpu.gl.glDeleteTextures(1, ctypes.byref(gpu.lut_tex))
        if gpu.glow_tex is not None:
            gpu.gl.glDeleteTextures(1, ctypes.byref(gpu.glow_tex))
        gpu.gl.glDeleteFramebuffers(1, ctypes.byref(gpu.fb))
        gpu._release_current()
        gpu.egl.eglDestroyContext.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        gpu.egl.eglTerminate.argtypes = [ctypes.c_void_p]
        gpu.egl.eglDestroyContext(gpu.dpy, gpu.ctx)
        gpu.egl.eglTerminate(gpu.dpy)
    except Exception as exc:
        print(f"  (gpu cleanup note: {exc})")
    del gpu
    gc.collect()
    worker = fb.GpuWorker(script_path=FILMBOX_PATH)
    worker.start()
    t_w0 = time.monotonic()
    while worker.is_warming() and time.monotonic() - t_w0 < 15.0:
        time.sleep(0.05)
    print(f"GpuWorker ready={worker.is_ready()} state={worker.state} "
          f"spawn={ms(time.monotonic() - t_w0)}ms | {mem_info()}")
    w_rows = []
    if worker.is_ready():
        for i in range(3):
            src = OUT_DIR / f"LUT_13_cf2_{i}_8mp.jpg"
            t0 = time.monotonic()
            out_p = worker.render(src, "LUT:fuji_classic_chrome", LUT_13,
                                  full_res=True, colour_fix=fb.COLOUR_FIX_PRESETS[2])
            dt = ms(time.monotonic() - t0)
            w_rows.append({"rep": i + 1, "wall_ms": dt, "out": str(out_p)})
            print(f"  worker rep {i+1}: wall={dt:6.1f}ms out={out_p.name if out_p else None}")
    worker.stop()
    results["shipped_gpu_worker"] = w_rows

    # Summary print
    print("\n================ MEDIAN SUMMARY ================")
    for key in ("LUT_13_cf2", "LUT_33_cf2"):
        rows = results[key]
        print(f"\n[{key}]")
        for field in ("mode_to_still_ms", "ae_wait_ms", "t0_capture_file_ms",
                      "mode_to_prev_ms", "stream_stop_ms", "t1_decode_ms",
                      "glow_ms", "setup_ms", "t2_crop_tobytes_ms", "t2_gl_texsub_ms",
                      "t2_total_ms", "t3_gl_draw_ms", "t3_gl_readpixels_ms",
                      "t3_pil_unpack_paste_ms", "t3_total_ms", "gpu_total_ms",
                      "t4_save_ms", "stream_restart_ms", "render_wall_ms",
                      "shutter_to_saved_ms", "shutter_to_live_ms"):
            print(f"  {field:24s}: {fmt_stats([r[field] for r in rows])}")

    for key in ("NORMAL_cf0", "NORMAL_cf2"):
        rows = results[key]
        print(f"\n[{key}]")
        for field in ("mode_to_still_ms", "ae_wait_ms", "t0_capture_file_ms",
                      "mode_to_prev_ms", "t1_decode_ms", "t_cf_cpu_ms",
                      "t4_save_ms", "shutter_to_saved_ms"):
            print(f"  {field:24s}: {fmt_stats([r[field] for r in rows])}")

    json_path = Path("/tmp/bench_3_1_results.json")
    json_path.write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\nJSON saved to {json_path}")

    # Clean up temporary images on SD card
    shutil.rmtree(OUT_DIR, ignore_errors=True)


if __name__ == "__main__":
    main()
