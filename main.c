// inmking player for 3DS (video + audio)
// 映像: sdmc:/inmking/video.mjv (MJPEG, 上画面に表示)
// 音声: 本体に埋め込んだ music.bin (Opus)
// A: 一時停止/再開   START: 終了

#include <3ds.h>
#include <opusfile.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "music_bin.h"   // data/music.bin から自動生成 (music_bin, music_bin_size)

#define VIDEO_PATH "sdmc:/inmking/video.mjv"

/* ---------------- 音声 ---------------- */

#define SAMPLE_RATE     48000
#define SAMPLES_PER_BUF 4096
#define CHANNELS        2
#define WAVEBUF_COUNT   3
#define BUF_BYTES       (SAMPLES_PER_BUF * CHANNELS * sizeof(int16_t))

static ndspWaveBuf waveBufs[WAVEBUF_COUNT];
static int16_t *audioData = NULL;
static OggOpusFile *opusFile = NULL;

static void fill_buffer(ndspWaveBuf *wb) {
    int total = 0;
    while (total < SAMPLES_PER_BUF) {
        int16_t *dst = wb->data_pcm16 + total * CHANNELS;
        int room = (SAMPLES_PER_BUF - total) * CHANNELS;
        int got = op_read_stereo(opusFile, dst, room);
        if (got <= 0) {
            op_pcm_seek(opusFile, 0);   // ループ
            continue;
        }
        total += got;
    }
    wb->nsamples = total;
    DSP_FlushDataCache(wb->data_pcm16, BUF_BYTES);
    ndspChnWaveBufAdd(0, wb);
}

static bool audio_init(char *msg, size_t n) {
    Result rc = ndspInit();
    if (R_FAILED(rc)) {
        snprintf(msg, n, "No sound: put dspfirm.cdc in sdmc:/3ds/");
        return false;
    }
    int err = 0;
    opusFile = op_open_memory(music_bin, music_bin_size, &err);
    if (!opusFile) {
        snprintf(msg, n, "Cannot open music data (%d)", err);
        ndspExit();
        return false;
    }
    audioData = linearAlloc(BUF_BYTES * WAVEBUF_COUNT);
    if (!audioData) {
        snprintf(msg, n, "Out of memory");
        op_free(opusFile); opusFile = NULL;
        ndspExit();
        return false;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, SAMPLE_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12] = {0};
    mix[0] = 1.0f; mix[1] = 1.0f;
    ndspChnSetMix(0, mix);

    memset(waveBufs, 0, sizeof waveBufs);
    for (int i = 0; i < WAVEBUF_COUNT; i++) {
        waveBufs[i].data_vaddr = (u8 *)audioData + i * BUF_BYTES;
        waveBufs[i].status = NDSP_WBUF_DONE;
    }
    return true;
}

static void audio_pump(void) {
    for (int i = 0; i < WAVEBUF_COUNT; i++)
        if (waveBufs[i].status == NDSP_WBUF_DONE) fill_buffer(&waveBufs[i]);
}

/* ---------------- 映像 ---------------- */

#define JBUF_SIZE (256 * 1024)

typedef struct {
    FILE *fp;
    u32 fps, frames, width, height;
    u32 *offs;
    long dataStart;
    u8 *jbuf;
} Video;

static Video vid;

struct my_err {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
};

static void my_error_exit(j_common_ptr cinfo) {
    struct my_err *e = (struct my_err *)cinfo->err;
    longjmp(e->jb, 1);
}

static bool video_open(const char *path) {
    memset(&vid, 0, sizeof vid);
    vid.fp = fopen(path, "rb");
    if (!vid.fp) return false;
    char magic[4];
    u32 hdr[5];
    if (fread(magic, 1, 4, vid.fp) != 4 || memcmp(magic, "MJV1", 4) ||
        fread(hdr, 4, 5, vid.fp) != 5) {
        fclose(vid.fp); vid.fp = NULL; return false;
    }
    vid.fps = hdr[0]; vid.frames = hdr[1]; vid.width = hdr[2]; vid.height = hdr[3];
    if (!vid.fps || !vid.frames || vid.width > 400 || vid.height > 240) {
        fclose(vid.fp); vid.fp = NULL; return false;
    }
    vid.offs = malloc(sizeof(u32) * (vid.frames + 1));
    vid.jbuf = malloc(JBUF_SIZE);
    if (!vid.offs || !vid.jbuf ||
        fread(vid.offs, 4, vid.frames + 1, vid.fp) != vid.frames + 1) {
        free(vid.offs); free(vid.jbuf);
        fclose(vid.fp); vid.fp = NULL; return false;
    }
    vid.dataStart = 24 + (long)(vid.frames + 1) * 4;
    return true;
}

// 1フレームをデコードして上画面フレームバッファに書き込む
static bool video_draw(u32 idx) {
    u32 off = vid.offs[idx];
    u32 size = vid.offs[idx + 1] - off;
    if (size == 0 || size > JBUF_SIZE) return false;
    fseek(vid.fp, vid.dataStart + off, SEEK_SET);
    if (fread(vid.jbuf, 1, size, vid.fp) != size) return false;

    struct jpeg_decompress_struct c;
    struct my_err jerr;
    c.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_error_exit;
    if (setjmp(jerr.jb)) {
        jpeg_destroy_decompress(&c);
        return false;
    }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, vid.jbuf, size);
    jpeg_read_header(&c, TRUE);
    c.out_color_space = JCS_EXT_BGR;
    c.dct_method = JDCT_IFAST;
    c.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&c);

    u16 fw, fh;
    u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);   // 240(高さ) x 400(幅), 列優先
    int w = c.output_width, h = c.output_height;
    if (w > 400) w = 400;
    int xoff = (400 - w) / 2;
    int yoff = (240 - h) / 2;
    u8 row[400 * 3 + 16];
    JSAMPROW rp = row;
    int y = 0;
    while (c.output_scanline < c.output_height) {
        jpeg_read_scanlines(&c, &rp, 1);
        int yy = yoff + y;
        if (yy >= 0 && yy < 240) {
            for (int x = 0; x < w; x++) {
                u8 *p = fb + ((xoff + x) * 240 + (239 - yy)) * 3;
                p[0] = row[x * 3];
                p[1] = row[x * 3 + 1];
                p[2] = row[x * 3 + 2];
            }
        }
        y++;
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    return true;
}

/* ---------------- main ---------------- */

int main(void) {
    gfxInitDefault();
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    consoleInit(GFX_BOTTOM, NULL);

    printf("inmking\n\n");
    printf("A: pause / resume\nSTART: exit\n\n");

    char msg[96] = "";
    bool audioOk = audio_init(msg, sizeof msg);
    if (!audioOk) printf("%s\n", msg);

    bool videoOk = video_open(VIDEO_PATH);
    if (!videoOk) printf("No video: put video.mjv in sdmc:/inmking/\n");

    // 上画面を黒で初期化(両バッファ)
    for (int i = 0; i < 2; i++) {
        u16 fw, fh;
        u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);
        memset(fb, 0, 240 * 400 * 3);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }

    bool paused = false;
    u64 startMs = osGetTime();
    u64 pauseMs = 0;
    long lastIdx = -1;

    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown();
        if (down & KEY_START) break;

        if (down & KEY_A) {
            paused = !paused;
            if (audioOk) ndspChnSetPaused(0, paused);
            if (paused) pauseMs = osGetTime();
            else startMs += osGetTime() - pauseMs;
        }

        if (audioOk) audio_pump();

        if (videoOk && !paused) {
            u64 now = osGetTime();
            u64 durMs = (u64)vid.frames * 1000 / vid.fps;
            u64 el = now - startMs;
            if (el >= durMs) { startMs = now; el = 0; lastIdx = -1; }
            long idx = (long)(el * vid.fps / 1000);
            if (idx >= (long)vid.frames) idx = vid.frames - 1;
            if (idx != lastIdx) {
                if (video_draw((u32)idx)) {
                    gfxFlushBuffers();
                    gfxSwapBuffers();
                }
                lastIdx = idx;
            }
        }
        gspWaitForVBlank();
    }

    if (audioOk) {
        ndspChnReset(0);
        ndspExit();
        linearFree(audioData);
        op_free(opusFile);
    }
    if (videoOk) {
        fclose(vid.fp);
        free(vid.offs);
        free(vid.jbuf);
    }
    gfxExit();
    return 0;
}
