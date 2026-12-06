/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * libmedia_jni (XenevaOS) -- android.media.MediaPlayer played by XenevaOS.
 *
 * Android's MediaPlayer is a client of mediaserver (NuPlayer, extractors,
 * Codec2) and audioserver (AudioFlinger, the audio HAL). An APK run by
 * AppHost has none of them: this library takes the place of Android's
 * libmedia_jni and answers MediaPlayer's native methods in the app's own
 * process. MediaPlayer's class loads "media_jni" and JNI_OnLoad registers
 * the methods; the Java side (listeners, its event handler, PlayerBase,
 * audio focus) is Android's own and unchanged.
 *
 *  - Source: the descriptor MediaPlayer hands over (a file, or a content
 *    provider's file), mapped read only. A file in the RAM disk maps its
 *    own pages, nothing is copied.
 *  - Formats: MP3 (minimp3, as XenevaOS's Accent player) and WAV (PCM 8,
 *    16, 24, 32 bit, 32-bit float). An MP3 is indexed frame by frame when
 *    prepared: exact duration, seeking to the frame.
 *  - Output: XenevaOS's sound device, /dev/sound, 48 kHz stereo 16 bit in
 *    4096-byte blocks. The device keys its client by thread, so the player
 *    thread registers itself (the kernel's Linux layer passes the call on).
 *    Other rates are resampled (linear). With no card the writes fail or
 *    return at once; the thread then keeps real time itself.
 *  - Events: prepared, completion, seek complete and errors go to
 *    MediaPlayer.postEventFromNative, like libmedia's listener.
 *
 * What other classes of Android's libmedia_jni do (MediaCodec, extractors,
 * the metadata retriever) is not here: their natives stay unregistered.
 */

#include <jni.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define TAG "XeMedia"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

/* ---- XenevaOS's sound device ---- */

#define SOUND_REGISTER_SNDPLR	100
#define SOUND_UNREGISTER_SNDPLR 111
#define AURORA_SYSCALL_MAGIC	0x15062023

/* the kernel's AuFileIOControl */
typedef struct {
	int32_t syscall_magic;
	uint8_t uchar_1, uchar_2;
	uint16_t ushort_1, ushort_2;
	uint32_t uint_1, uint_2;
	uint64_t ulong_1, ulong_2;
} XeIoctl;

#define OUT_HZ	   48000
#define OUT_FRAMES 1024 /* one device block: 4096 bytes, 21.3 ms */
#define DEC_FRAMES 1152 /* the largest chunk a decoder step gives */

/* ---- MediaPlayer's constants ---- */

enum {
	MEDIA_PREPARED = 1,
	MEDIA_PLAYBACK_COMPLETE = 2,
	MEDIA_SEEK_COMPLETE = 4,
	MEDIA_ERROR = 100,
};
#define MEDIA_ERROR_UNKNOWN 1
#define MEDIA_ERROR_IO		(-1004)
#define MEDIA_ERROR_UNSUPPORTED (-1010)

enum State { ST_IDLE, ST_INITIALIZED, ST_PREPARING, ST_PREPARED, ST_STARTED, ST_PAUSED, ST_STOPPED, ST_COMPLETED, ST_ERROR };
enum Codec { CODEC_NONE, CODEC_MP3, CODEC_WAV };

typedef struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	jobject weak; /* the WeakReference MediaPlayer gave native_setup */
	int session;

	/* the source, mapped */
	void* map;
	size_t mapLen;
	int heap; /* not mappable: read into memory instead */
	const uint8_t* data;
	size_t size;

	/* what it holds */
	int parsed;
	int codec;
	int hz, channels;
	int64_t durMs;
	/* MP3: every frame's offset */
	uint32_t* frames;
	uint32_t nframes;
	int spf; /* samples per frame */
	size_t end;
	/* WAV */
	size_t wavData, wavLen;
	int wavFmt, wavBits, wavAlign;

	/* the player thread and what it is asked */
	pthread_t thread;
	int threadOn;
	int quit;
	int state;
	int asyncPrepare;
	int64_t seekMs; /* -1: none */
	int seekNotify;
	int looping;
	float volL, volR;

	/* where it is (written by the player thread) */
	volatile int64_t posMs;
	/* decoder position */
	uint32_t frameAt; /* MP3 frame */
	size_t wavAt;	  /* WAV byte offset in the data chunk */
	uint64_t srcFrames;
	int64_t baseMs;
	mp3dec_t mp3;
	mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
} Player;

static JavaVM* g_vm;
static jclass g_mpClass;
static jfieldID g_context;
static jmethodID g_postEvent;
static jmethodID g_parcelWriteInt;

/* ---- small helpers ---- */

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_ns(int64_t ns) {
	if (ns <= 0)
		return;
	struct timespec ts = {(time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL)};
	nanosleep(&ts, NULL);
}

static uint32_t le32(const uint8_t* p) {
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t le16(const uint8_t* p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}

static void throwNew(JNIEnv* env, const char* cls, const char* msg) {
	jclass c = (*env)->FindClass(env, cls);
	if (c)
		(*env)->ThrowNew(env, c, msg);
}

static Player* player(JNIEnv* env, jobject thiz) {
	return (Player*)(intptr_t)(*env)->GetLongField(env, thiz, g_context);
}

/* an event for MediaPlayer's handler (any thread; never under p->lock) */
static void post(Player* p, int what, int a1, int a2) {
	JNIEnv* env = NULL;
	int attached = 0;
	if ((*g_vm)->GetEnv(g_vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) {
		if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK)
			return;
		attached = 1;
	}
	(*env)->CallStaticVoidMethod(env, g_mpClass, g_postEvent, p->weak, what, a1, a2, NULL);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionDescribe(env);
		(*env)->ExceptionClear(env);
	}
	if (attached)
		(*g_vm)->DetachCurrentThread(g_vm);
}

/* ---- the source ---- */

static void unmap_source(Player* p) {
	if (p->map) {
		if (p->heap)
			free(p->map);
		else
			munmap(p->map, p->mapLen);
	}
	free(p->frames);
	p->map = NULL;
	p->mapLen = 0;
	p->heap = 0;
	p->data = NULL;
	p->size = 0;
	p->frames = NULL;
	p->nframes = 0;
	p->parsed = 0;
	p->codec = CODEC_NONE;
	p->durMs = 0;
}

/* length < 0 or past the end: to the end of the file */
static int map_source(Player* p, int fd, int64_t off, int64_t len) {
	struct stat st;
	if (fstat(fd, &st) != 0)
		return -errno;
	int64_t size = st.st_size;
	if (off < 0 || off > size)
		return -EINVAL;
	if (len < 0 || len > size - off)
		len = size - off;
	if (len <= 0)
		return -EINVAL;
	int64_t base = off & ~(int64_t)4095;
	size_t mlen = (size_t)(off - base + len);
	void* m = mmap(NULL, mlen, PROT_READ, MAP_PRIVATE, fd, base);
	if (m != MAP_FAILED) {
		p->map = m;
		p->mapLen = mlen;
		p->data = (const uint8_t*)m + (off - base);
	} else {
		uint8_t* b = (uint8_t*)malloc((size_t)len);
		if (!b)
			return -ENOMEM;
		size_t got = 0;
		while (got < (size_t)len) {
			ssize_t r = pread(fd, b + got, (size_t)len - got, off + (int64_t)got);
			if (r <= 0)
				break;
			got += (size_t)r;
		}
		if (got == 0) {
			free(b);
			return -EIO;
		}
		p->map = b;
		p->mapLen = got;
		p->heap = 1;
		p->data = b;
		len = (int64_t)got;
	}
	p->size = (size_t)len;
	return 0;
}

/* ---- formats ---- */

static int parse_wav(Player* p) {
	const uint8_t* d = p->data;
	size_t n = p->size;
	if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4))
		return -1;
	int haveFmt = 0, haveData = 0;
	size_t pos = 12;
	while (pos + 8 <= n && !(haveFmt && haveData)) {
		uint32_t csz = le32(d + pos + 4);
		size_t body = pos + 8;
		if (!memcmp(d + pos, "fmt ", 4) && csz >= 16 && body + 16 <= n) {
			p->wavFmt = le16(d + body);
			p->channels = le16(d + body + 2);
			p->hz = (int)le32(d + body + 4);
			p->wavAlign = le16(d + body + 12);
			p->wavBits = le16(d + body + 14);
			if (p->wavFmt == 0xFFFE && csz >= 26 && body + 26 <= n)
				p->wavFmt = le16(d + body + 24); /* the sub-format's first word */
			haveFmt = 1;
		} else if (!memcmp(d + pos, "data", 4)) {
			p->wavData = body;
			p->wavLen = csz;
			if (p->wavLen > n - body)
				p->wavLen = n - body;
			haveData = 1;
		}
		if (csz > n - body)
			break;
		pos = body + csz + (csz & 1);
	}
	if (!haveFmt || !haveData)
		return -1;
	int bitsOk = (p->wavFmt == 1 && (p->wavBits == 8 || p->wavBits == 16 || p->wavBits == 24 || p->wavBits == 32)) ||
				 (p->wavFmt == 3 && p->wavBits == 32);
	if (!bitsOk || p->channels < 1 || p->channels > 8 || p->hz < 4000 || p->hz > 192000 ||
		p->wavAlign != p->channels * p->wavBits / 8)
		return -1;
	p->codec = CODEC_WAV;
	p->durMs = (int64_t)(p->wavLen / p->wavAlign) * 1000 / p->hz;
	return 0;
}

/* an ID3v2 tag in front: its size (a frame sync inside a picture would
 * otherwise be taken for audio) */
static size_t id3v2_size(const uint8_t* d, size_t n) {
	if (n < 10 || memcmp(d, "ID3", 3))
		return 0;
	size_t sz = ((size_t)(d[6] & 0x7f) << 21) | ((d[7] & 0x7f) << 14) | ((d[8] & 0x7f) << 7) | (d[9] & 0x7f);
	sz += 10;
	if (d[5] & 0x10)
		sz += 10; /* footer */
	return sz < n ? sz : n;
}

static int parse_mp3(Player* p) {
	const uint8_t* d = p->data;
	size_t end = p->size;
	if (end >= 128 && !memcmp(d + end - 128, "TAG", 3))
		end -= 128; /* ID3v1 */
	size_t pos = id3v2_size(d, end);
	uint32_t cap = 1024;
	p->frames = (uint32_t*)malloc(cap * sizeof(uint32_t));
	if (!p->frames)
		return -1;
	p->nframes = 0;
	p->hz = 0;
	uint64_t samples = 0;
	mp3dec_t dec;
	mp3dec_init(&dec);
	while (pos < end) {
		mp3dec_frame_info_t info;
		size_t left = end - pos;
		int n = mp3dec_decode_frame(&dec, d + pos, left > 0x7fffffff ? 0x7fffffff : (int)left, NULL, &info);
		if (info.frame_bytes <= 0)
			break;
		if (n > 0 && info.layer == 3) {
			if (!p->hz) {
				p->hz = info.hz;
				p->channels = info.channels;
				p->spf = n;
			}
			if (p->nframes == cap) {
				uint32_t* more = (uint32_t*)realloc(p->frames, cap * 2 * sizeof(uint32_t));
				if (!more)
					break;
				p->frames = more;
				cap *= 2;
			}
			p->frames[p->nframes++] = (uint32_t)(pos + info.frame_offset);
			samples += (uint64_t)n;
		}
		pos += (size_t)info.frame_bytes;
	}
	if (p->nframes < 2 || p->hz <= 0)
		return -1;
	p->end = end;
	p->codec = CODEC_MP3;
	p->durMs = (int64_t)(samples * 1000 / (uint64_t)p->hz);
	return 0;
}

static int parse(Player* p) {
	if (p->parsed)
		return 0;
	if (!p->data)
		return -1;
	if (parse_wav(p) != 0 && parse_mp3(p) != 0) {
		LOGW("not a format this player knows (MP3, WAV)");
		return -1;
	}
	p->parsed = 1;
	LOGI("%s, %d Hz, %d channel(s), %lld ms", p->codec == CODEC_MP3 ? "MP3" : "WAV", p->hz, p->channels,
		 (long long)p->durMs);
	return 0;
}

/* decoder at ms (the player thread, or a caller before it starts) */
static void decoder_seek(Player* p, int64_t ms) {
	if (ms < 0)
		ms = 0;
	if (ms > p->durMs)
		ms = p->durMs;
	if (p->codec == CODEC_MP3) {
		uint64_t f = (uint64_t)ms * (uint64_t)p->hz / 1000 / (uint64_t)p->spf;
		if (f >= p->nframes)
			f = p->nframes;
		p->frameAt = (uint32_t)f;
		mp3dec_init(&p->mp3);
		p->baseMs = (int64_t)((uint64_t)p->frameAt * (uint64_t)p->spf * 1000 / (uint64_t)p->hz);
	} else if (p->codec == CODEC_WAV) {
		uint64_t frame = (uint64_t)ms * (uint64_t)p->hz / 1000;
		p->wavAt = (size_t)(frame * (uint64_t)p->wavAlign);
		if (p->wavAt > p->wavLen)
			p->wavAt = p->wavLen - p->wavLen % p->wavAlign;
		p->baseMs = (int64_t)(frame * 1000 / (uint64_t)p->hz);
	}
	p->srcFrames = 0;
	p->posMs = p->baseMs;
}

static int16_t clip16(int32_t v) {
	return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

static int16_t wav_sample(const Player* p, const uint8_t* s) {
	switch (p->wavBits) {
	case 8:
		return (int16_t)(((int)s[0] - 128) << 8);
	case 16:
		return (int16_t)le16(s);
	case 24:
		return (int16_t)(s[1] | (s[2] << 8));
	default:
		if (p->wavFmt == 3) {
			float f;
			memcpy(&f, s, 4);
			return clip16((int32_t)(f * 32767.0f));
		}
		return (int16_t)(s[2] | (s[3] << 8));
	}
}

/* the next stretch of audio, as stereo 16 bit at the source's rate;
 * 0 at the end */
static int decode(Player* p, int16_t* out /* DEC_FRAMES * 2 */) {
	if (p->codec == CODEC_MP3) {
		mp3d_sample_t* pcm = p->pcm;
		while (p->frameAt < p->nframes) {
			uint32_t off = p->frames[p->frameAt++];
			mp3dec_frame_info_t info;
			size_t left = p->end - off;
			int n = mp3dec_decode_frame(&p->mp3, p->data + off, left > 0x7fffffff ? 0x7fffffff : (int)left, pcm, &info);
			if (n <= 0)
				continue; /* a damaged frame, or the reservoir not yet filled after a seek */
			if (n > DEC_FRAMES)
				n = DEC_FRAMES;
			if (info.channels == 1) {
				for (int i = 0; i < n; i++)
					out[i * 2] = out[i * 2 + 1] = pcm[i];
			} else
				memcpy(out, pcm, (size_t)n * 2 * sizeof(int16_t));
			return n;
		}
		return 0;
	}
	if (p->codec == CODEC_WAV) {
		size_t left = (p->wavLen - p->wavAt) / (size_t)p->wavAlign;
		int n = left > DEC_FRAMES ? DEC_FRAMES : (int)left;
		const uint8_t* s = p->data + p->wavData + p->wavAt;
		int bps = p->wavBits / 8;
		for (int i = 0; i < n; i++, s += p->wavAlign) {
			int16_t l = wav_sample(p, s);
			int16_t r = p->channels > 1 ? wav_sample(p, s + bps) : l;
			out[i * 2] = l;
			out[i * 2 + 1] = r;
		}
		p->wavAt += (size_t)n * (size_t)p->wavAlign;
		return n;
	}
	return 0;
}

/* ---- the device ---- */

static int snd_open(void) {
	int fd = open("/dev/sound", O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		LOGW("no /dev/sound (%d): playing silently", errno);
		return -1;
	}
	XeIoctl c;
	memset(&c, 0, sizeof(c));
	c.syscall_magic = AURORA_SYSCALL_MAGIC;
	c.uint_1 = 0;		   /* no sleep in the kernel per block */
	c.uint_2 = 0xFFFFFFFF; /* no card of its own: the default output */
	if (ioctl(fd, SOUND_REGISTER_SNDPLR, &c) != 0) {
		LOGW("sound device refused the player (%d): playing silently", errno);
		close(fd);
		return -1;
	}
	return fd;
}

static void snd_close(int fd) {
	if (fd < 0)
		return;
	XeIoctl c;
	memset(&c, 0, sizeof(c));
	c.syscall_magic = AURORA_SYSCALL_MAGIC;
	ioctl(fd, SOUND_UNREGISTER_SNDPLR, &c);
	close(fd);
}

/* ---- the player thread ---- */

typedef struct {
	double pos; /* source position, relative to the current chunk */
	int16_t prevL, prevR;
} Resampler;

static void* play_thread(void* arg) {
	Player* p = (Player*)arg;
	JNIEnv* env = NULL;
	(*g_vm)->AttachCurrentThread(g_vm, &env, NULL);

	pthread_mutex_lock(&p->lock);
	if (p->asyncPrepare) {
		p->asyncPrepare = 0;
		/* the scan (an MP3's frame index) without the lock: the app's
		 * thread may ask for the position or pause meanwhile */
		pthread_mutex_unlock(&p->lock);
		int rc = parse(p);
		pthread_mutex_lock(&p->lock);
		if (rc == 0) {
			decoder_seek(p, 0);
			p->state = ST_PREPARED;
		} else
			p->state = ST_ERROR;
		pthread_mutex_unlock(&p->lock);
		if (rc == 0)
			post(p, MEDIA_PREPARED, 0, 0);
		else
			post(p, MEDIA_ERROR, MEDIA_ERROR_UNKNOWN, MEDIA_ERROR_UNSUPPORTED);
		pthread_mutex_lock(&p->lock);
	}

	int snd = -1, sndTried = 0;
	int16_t chunk[DEC_FRAMES * 2];
	int16_t block[OUT_FRAMES * 2];
	int fill = 0;
	Resampler rs = {0, 0, 0};
	int64_t t0 = 0, outFrames = 0;

	while (!p->quit) {
		if (p->seekMs >= 0) {
			int notify = p->seekNotify;
			decoder_seek(p, p->seekMs);
			p->seekMs = -1;
			p->seekNotify = 0;
			fill = 0;
			rs.pos = 0;
			t0 = 0;
			if (notify) {
				pthread_mutex_unlock(&p->lock);
				post(p, MEDIA_SEEK_COMPLETE, 0, 0);
				pthread_mutex_lock(&p->lock);
			}
			continue;
		}
		if (p->state != ST_STARTED || !p->parsed) {
			t0 = 0;
			pthread_cond_wait(&p->cond, &p->lock);
			continue;
		}
		float vl = p->volL, vr = p->volR;
		pthread_mutex_unlock(&p->lock);

		if (!sndTried) {
			snd = snd_open();
			sndTried = 1;
		}
		int n = decode(p, chunk);
		if (n == 0) {
			/* the end: what is left of the block, padded, then completion */
			if (fill > 0) {
				memset(block + fill * 2, 0, (size_t)(OUT_FRAMES - fill) * 4);
				if (snd >= 0)
					write(snd, block, sizeof(block));
				fill = 0;
			}
			pthread_mutex_lock(&p->lock);
			if (p->seekMs >= 0 || p->state != ST_STARTED)
				continue;
			if (p->looping) {
				decoder_seek(p, 0);
				continue;
			}
			p->state = ST_COMPLETED;
			p->posMs = p->durMs;
			pthread_mutex_unlock(&p->lock);
			post(p, MEDIA_PLAYBACK_COMPLETE, 0, 0);
			pthread_mutex_lock(&p->lock);
			continue;
		}

		/* to 48 kHz (linear), at the player's volume */
		double step = (double)p->hz / OUT_HZ;
		int i = 0;
		while (1) {
			int16_t l, r;
			if (p->hz == OUT_HZ) {
				if (i >= n)
					break;
				l = chunk[i * 2];
				r = chunk[i * 2 + 1];
				i++;
			} else {
				int k = rs.pos < 0 ? -1 : (int)rs.pos;
				if (k + 1 > n - 1)
					break;
				double t = rs.pos - k;
				int32_t l0 = k < 0 ? rs.prevL : chunk[k * 2], r0 = k < 0 ? rs.prevR : chunk[k * 2 + 1];
				int32_t l1 = chunk[(k + 1) * 2], r1 = chunk[(k + 1) * 2 + 1];
				l = (int16_t)(l0 + (int32_t)((l1 - l0) * t));
				r = (int16_t)(r0 + (int32_t)((r1 - r0) * t));
				rs.pos += step;
			}
			block[fill * 2] = clip16((int32_t)(l * vl));
			block[fill * 2 + 1] = clip16((int32_t)(r * vr));
			if (++fill == OUT_FRAMES) {
				ssize_t w = snd >= 0 ? write(snd, block, sizeof(block)) : -1;
				(void)w;
				fill = 0;
				/* keep real time: a device that takes blocks at once (or
				 * none at all) would let the decoder run ahead */
				int64_t t = now_ns();
				if (t0 == 0) {
					t0 = t;
					outFrames = 0;
				}
				outFrames += OUT_FRAMES;
				int64_t ahead = outFrames * 1000000000LL / OUT_HZ - (t - t0);
				if (ahead > 200000000LL)
					sleep_ns(ahead - 100000000LL);
			}
		}
		if (p->hz != OUT_HZ) {
			rs.pos -= n;
			rs.prevL = chunk[(n - 1) * 2];
			rs.prevR = chunk[(n - 1) * 2 + 1];
		}

		pthread_mutex_lock(&p->lock);
		p->srcFrames += (uint64_t)n;
		p->posMs = p->baseMs + (int64_t)(p->srcFrames * 1000 / (uint64_t)p->hz);
	}
	pthread_mutex_unlock(&p->lock);
	snd_close(snd);
	(*g_vm)->DetachCurrentThread(g_vm);
	return NULL;
}

static void start_thread(Player* p) {
	if (p->threadOn)
		return;
	p->quit = 0;
	if (pthread_create(&p->thread, NULL, play_thread, p) == 0) {
		p->threadOn = 1;
		pthread_setname_np(p->thread, "XeMediaPlayer");
	}
}

static void stop_thread(Player* p) {
	if (!p->threadOn)
		return;
	pthread_mutex_lock(&p->lock);
	p->quit = 1;
	pthread_cond_broadcast(&p->cond);
	pthread_mutex_unlock(&p->lock);
	pthread_join(p->thread, NULL);
	p->threadOn = 0;
}

static void reset_player(Player* p) {
	stop_thread(p);
	unmap_source(p);
	p->state = ST_IDLE;
	p->seekMs = -1;
	p->seekNotify = 0;
	p->asyncPrepare = 0;
	p->posMs = 0;
	p->looping = 0;
}

/* ---- MediaPlayer's native methods ---- */

static void mp_native_init(JNIEnv* env, jclass clazz) {
	(void)env;
	(void)clazz;
}

static void mp_native_setup(JNIEnv* env, jobject thiz, jobject weak, jobject attribution, jint session) {
	(void)attribution;
	Player* p = (Player*)calloc(1, sizeof(Player));
	if (!p) {
		throwNew(env, "java/lang/RuntimeException", "Out of memory");
		return;
	}
	pthread_mutex_init(&p->lock, NULL);
	pthread_cond_init(&p->cond, NULL);
	p->weak = (*env)->NewGlobalRef(env, weak);
	static int sessions = 0;
	p->session = session > 0 ? session : __atomic_add_fetch(&sessions, 1, __ATOMIC_RELAXED);
	p->seekMs = -1;
	p->volL = p->volR = 1.0f;
	(*env)->SetLongField(env, thiz, g_context, (jlong)(intptr_t)p);
}

static void mp_release(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	if (!p)
		return;
	(*env)->SetLongField(env, thiz, g_context, 0);
	reset_player(p);
	(*env)->DeleteGlobalRef(env, p->weak);
	pthread_mutex_destroy(&p->lock);
	pthread_cond_destroy(&p->cond);
	free(p);
}

static void mp_reset(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	if (p)
		reset_player(p);
}

static void set_source_fd(JNIEnv* env, Player* p, int fd, int64_t off, int64_t len) {
	if (!p) {
		throwNew(env, "java/lang/IllegalStateException", NULL);
		return;
	}
	if (p->state != ST_IDLE)
		reset_player(p);
	int rc = map_source(p, fd, off, len);
	if (rc != 0) {
		throwNew(env, "java/io/IOException", "setDataSource failed.");
		return;
	}
	p->state = ST_INITIALIZED;
}

static int fd_of(JNIEnv* env, jobject fdObj) {
	jclass c = (*env)->FindClass(env, "java/io/FileDescriptor");
	jfieldID f = c ? (*env)->GetFieldID(env, c, "descriptor", "I") : NULL;
	return f && fdObj ? (*env)->GetIntField(env, fdObj, f) : -1;
}

static void mp_setDataSourceFD(JNIEnv* env, jobject thiz, jobject fdObj, jlong off, jlong len) {
	int fd = fd_of(env, fdObj);
	if (fd < 0) {
		throwNew(env, "java/lang/IllegalArgumentException", NULL);
		return;
	}
	set_source_fd(env, player(env, thiz), fd, off, len);
}

static void mp_setDataSourcePath(JNIEnv* env, jobject thiz, jobject http, jstring path, jobjectArray keys,
								 jobjectArray values) {
	(void)http;
	(void)keys;
	(void)values;
	if (!path) {
		throwNew(env, "java/lang/IllegalArgumentException", NULL);
		return;
	}
	const char* s = (*env)->GetStringUTFChars(env, path, NULL);
	const char* file = s;
	if (!strncmp(file, "file://", 7))
		file += 7;
	int fd = file[0] == '/' ? open(file, O_RDONLY | O_CLOEXEC) : -1;
	if (fd < 0) {
		LOGW("cannot open %s: only local files play here", s);
		(*env)->ReleaseStringUTFChars(env, path, s);
		throwNew(env, "java/io/IOException", "setDataSource failed.");
		return;
	}
	(*env)->ReleaseStringUTFChars(env, path, s);
	set_source_fd(env, player(env, thiz), fd, 0, -1);
	close(fd);
}

static void mp_setDataSourceCallback(JNIEnv* env, jobject thiz, jobject source) {
	(void)thiz;
	(void)source;
	throwNew(env, "java/lang/IllegalArgumentException", "MediaDataSource is not supported here");
}

static jint mp_prepare(JNIEnv* env, jobject thiz, jobject piid) {
	(void)piid;
	Player* p = player(env, thiz);
	if (!p) {
		throwNew(env, "java/lang/IllegalStateException", NULL);
		return -1;
	}
	stop_thread(p);
	if (parse(p) != 0) {
		p->state = ST_ERROR;
		return 1;
	}
	decoder_seek(p, 0);
	p->state = ST_PREPARED;
	start_thread(p);
	return 0;
}

static jint mp_prepareAsync(JNIEnv* env, jobject thiz, jobject piid) {
	(void)piid;
	Player* p = player(env, thiz);
	if (!p || (p->state != ST_INITIALIZED && p->state != ST_STOPPED)) {
		throwNew(env, "java/lang/IllegalStateException", NULL);
		return -1;
	}
	stop_thread(p);
	p->state = ST_PREPARING;
	p->asyncPrepare = 1;
	start_thread(p);
	return 0;
}

static void mp_start(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	if (!p) {
		throwNew(env, "java/lang/IllegalStateException", NULL);
		return;
	}
	pthread_mutex_lock(&p->lock);
	if (p->state == ST_COMPLETED)
		p->seekMs = 0; /* playing again from the start */
	if (p->state == ST_PREPARED || p->state == ST_PAUSED || p->state == ST_COMPLETED || p->state == ST_STARTED)
		p->state = ST_STARTED;
	pthread_cond_broadcast(&p->cond);
	pthread_mutex_unlock(&p->lock);
}

static void mp_pause(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	if (p->state == ST_STARTED)
		p->state = ST_PAUSED;
	pthread_mutex_unlock(&p->lock);
}

static void mp_stop(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	if (p->state != ST_IDLE && p->state != ST_INITIALIZED && p->state != ST_ERROR) {
		p->state = ST_STOPPED;
		p->seekMs = 0;
		p->seekNotify = 0;
		pthread_cond_broadcast(&p->cond);
	}
	pthread_mutex_unlock(&p->lock);
}

static void mp_seekTo(JNIEnv* env, jobject thiz, jlong ms, jint mode) {
	(void)mode;
	Player* p = player(env, thiz);
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	if (!p->parsed) {
		pthread_mutex_unlock(&p->lock);
		return;
	}
	if (p->state == ST_COMPLETED)
		p->state = ST_PAUSED;
	p->seekMs = ms < 0 ? 0 : ms;
	p->seekNotify = 1;
	p->posMs = p->seekMs > p->durMs ? p->durMs : p->seekMs;
	pthread_cond_broadcast(&p->cond);
	pthread_mutex_unlock(&p->lock);
}

static jint mp_getCurrentPosition(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	return p ? (jint)p->posMs : 0;
}

static jint mp_getDuration(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	return p && p->parsed ? (jint)p->durMs : -1;
}

static jboolean mp_isPlaying(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	return p && p->state == ST_STARTED;
}

static void mp_setVolume(JNIEnv* env, jobject thiz, jfloat l, jfloat r) {
	Player* p = player(env, thiz);
	if (!p)
		return;
	p->volL = l < 0 ? 0 : l > 1 ? 1 : l;
	p->volR = r < 0 ? 0 : r > 1 ? 1 : r;
}

static void mp_setLooping(JNIEnv* env, jobject thiz, jboolean on) {
	Player* p = player(env, thiz);
	if (p)
		p->looping = on;
}

static jboolean mp_isLooping(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	return p && p->looping;
}

static jint mp_getAudioSessionId(JNIEnv* env, jobject thiz) {
	Player* p = player(env, thiz);
	return p ? p->session : 0;
}

static void mp_setAudioSessionId(JNIEnv* env, jobject thiz, jint id) {
	Player* p = player(env, thiz);
	if (p && id > 0)
		p->session = id;
}

/* invoke(): only the track list is asked of it (after every prepare):
 * none, no subtitle tracks */
static jint mp_invoke(JNIEnv* env, jobject thiz, jobject request, jobject reply) {
	(void)thiz;
	(void)request;
	if (reply)
		(*env)->CallVoidMethod(env, reply, g_parcelWriteInt, 0);
	return 0;
}

static jobject mp_getPlaybackParams(JNIEnv* env, jobject thiz) {
	(void)thiz;
	jclass c = (*env)->FindClass(env, "android/media/PlaybackParams");
	if (!c)
		return NULL;
	jobject o = (*env)->NewObject(env, c, (*env)->GetMethodID(env, c, "<init>", "()V"));
	jmethodID speed = (*env)->GetMethodID(env, c, "setSpeed", "(F)Landroid/media/PlaybackParams;");
	jmethodID pitch = (*env)->GetMethodID(env, c, "setPitch", "(F)Landroid/media/PlaybackParams;");
	if (o && speed && pitch) {
		(*env)->CallObjectMethod(env, o, speed, 1.0f);
		(*env)->CallObjectMethod(env, o, pitch, 1.0f);
	}
	return o;
}

static jobject mp_getSyncParams(JNIEnv* env, jobject thiz) {
	(void)thiz;
	jclass c = (*env)->FindClass(env, "android/media/SyncParams");
	return c ? (*env)->NewObject(env, c, (*env)->GetMethodID(env, c, "<init>", "()V")) : NULL;
}

/* what has no meaning without video, effects, DRM or routing */
static void mp_noop(JNIEnv* env, jobject thiz) {
	(void)env;
	(void)thiz;
}
static void mp_noopObj(JNIEnv* env, jobject thiz, jobject o) {
	(void)env;
	(void)thiz;
	(void)o;
}
static void mp_noopInt(JNIEnv* env, jobject thiz, jint v) {
	(void)env;
	(void)thiz;
	(void)v;
}
static void mp_noopLong(JNIEnv* env, jobject thiz, jlong v) {
	(void)env;
	(void)thiz;
	(void)v;
}
static void mp_noopFloat(JNIEnv* env, jobject thiz, jfloat v) {
	(void)env;
	(void)thiz;
	(void)v;
}
static void mp_noopBool(JNIEnv* env, jobject thiz, jboolean v) {
	(void)env;
	(void)thiz;
	(void)v;
}
static void mp_noopBytes(JNIEnv* env, jobject thiz, jbyteArray a, jbyteArray b) {
	(void)env;
	(void)thiz;
	(void)a;
	(void)b;
}
static jint mp_zero(JNIEnv* env, jobject thiz) {
	(void)env;
	(void)thiz;
	return 0;
}
static jint mp_zeroObj(JNIEnv* env, jobject thiz, jobject o) {
	(void)env;
	(void)thiz;
	(void)o;
	return 0;
}
static jint mp_streamType(JNIEnv* env, jobject thiz) {
	(void)env;
	(void)thiz;
	return 3; /* STREAM_MUSIC */
}
static jboolean mp_trueInt(JNIEnv* env, jobject thiz, jint v) {
	(void)env;
	(void)thiz;
	(void)v;
	return JNI_TRUE;
}
static jboolean mp_falseIntObj(JNIEnv* env, jobject thiz, jint v, jobject o) {
	(void)env;
	(void)thiz;
	(void)v;
	(void)o;
	return JNI_FALSE;
}
static jboolean mp_getMetadata(JNIEnv* env, jobject thiz, jboolean a, jboolean b, jobject parcel) {
	(void)env;
	(void)thiz;
	(void)a;
	(void)b;
	(void)parcel;
	return JNI_FALSE;
}
static jobject mp_nullObj(JNIEnv* env, jobject thiz) {
	(void)env;
	(void)thiz;
	return NULL;
}
static jobject mp_nullObjInt(JNIEnv* env, jobject thiz, jint v) {
	(void)env;
	(void)thiz;
	(void)v;
	return NULL;
}
static jint mp_applyVolumeShaper(JNIEnv* env, jobject thiz, jobject cfg, jobject op) {
	(void)env;
	(void)thiz;
	(void)cfg;
	(void)op;
	return 0;
}
static jint mp_setRetransmitEndpoint(JNIEnv* env, jobject thiz, jstring addr, jint port) {
	(void)env;
	(void)thiz;
	(void)addr;
	(void)port;
	return -38; /* INVALID_OPERATION */
}
static jint mp_pullBatteryData(JNIEnv* env, jclass clazz, jobject reply) {
	(void)env;
	(void)clazz;
	(void)reply;
	return 0;
}

static const JNINativeMethod g_methods[] = {
	{"native_init", "()V", (void*)mp_native_init},
	{"native_setup", "(Ljava/lang/Object;Landroid/os/Parcel;I)V", (void*)mp_native_setup},
	{"native_finalize", "()V", (void*)mp_release},
	{"_release", "()V", (void*)mp_release},
	{"_reset", "()V", (void*)mp_reset},
	{"_setDataSource", "(Ljava/io/FileDescriptor;JJ)V", (void*)mp_setDataSourceFD},
	{"_setDataSource", "(Landroid/media/MediaDataSource;)V", (void*)mp_setDataSourceCallback},
	{"nativeSetDataSource", "(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V",
	 (void*)mp_setDataSourcePath},
	{"_prepare", "(Landroid/os/Parcel;)I", (void*)mp_prepare},
	{"_prepareAsync", "(Landroid/os/Parcel;)I", (void*)mp_prepareAsync},
	{"_start", "()V", (void*)mp_start},
	{"_pause", "()V", (void*)mp_pause},
	{"_stop", "()V", (void*)mp_stop},
	{"_seekTo", "(JI)V", (void*)mp_seekTo},
	{"getCurrentPosition", "()I", (void*)mp_getCurrentPosition},
	{"getDuration", "()I", (void*)mp_getDuration},
	{"isPlaying", "()Z", (void*)mp_isPlaying},
	{"_setVolume", "(FF)V", (void*)mp_setVolume},
	{"setLooping", "(Z)V", (void*)mp_setLooping},
	{"isLooping", "()Z", (void*)mp_isLooping},
	{"getAudioSessionId", "()I", (void*)mp_getAudioSessionId},
	{"native_setAudioSessionId", "(I)V", (void*)mp_setAudioSessionId},
	{"native_invoke", "(Landroid/os/Parcel;Landroid/os/Parcel;)I", (void*)mp_invoke},
	{"getPlaybackParams", "()Landroid/media/PlaybackParams;", (void*)mp_getPlaybackParams},
	{"setPlaybackParams", "(Landroid/media/PlaybackParams;)V", (void*)mp_noopObj},
	{"getSyncParams", "()Landroid/media/SyncParams;", (void*)mp_getSyncParams},
	{"setSyncParams", "(Landroid/media/SyncParams;)V", (void*)mp_noopObj},
	{"_setVideoSurface", "(Landroid/view/Surface;)V", (void*)mp_noopObj},
	{"getVideoWidth", "()I", (void*)mp_zero},
	{"getVideoHeight", "()I", (void*)mp_zero},
	{"_setAudioStreamType", "(I)V", (void*)mp_noopInt},
	{"_getAudioStreamType", "()I", (void*)mp_streamType},
	{"attachAuxEffect", "(I)V", (void*)mp_noopInt},
	{"_setAuxEffectSendLevel", "(F)V", (void*)mp_noopFloat},
	{"setNextMediaPlayer", "(Landroid/media/MediaPlayer;)V", (void*)mp_noopObj},
	{"_notifyAt", "(J)V", (void*)mp_noopLong},
	{"_prepareDrm", "([B[B)V", (void*)mp_noopBytes},
	{"_releaseDrm", "()V", (void*)mp_noop},
	{"native_enableDeviceCallback", "(Z)V", (void*)mp_noopBool},
	{"native_getRoutedDeviceId", "()I", (void*)mp_zero},
	{"native_setOutputDevice", "(I)Z", (void*)mp_trueInt},
	{"native_getMetadata", "(ZZLandroid/os/Parcel;)Z", (void*)mp_getMetadata},
	{"native_setMetadataFilter", "(Landroid/os/Parcel;)I", (void*)mp_zeroObj},
	{"native_getMetrics", "()Landroid/os/PersistableBundle;", (void*)mp_nullObj},
	{"native_getVolumeShaperState", "(I)Landroid/media/VolumeShaper$State;", (void*)mp_nullObjInt},
	{"native_applyVolumeShaper",
	 "(Landroid/media/VolumeShaper$Configuration;Landroid/media/VolumeShaper$Operation;)I",
	 (void*)mp_applyVolumeShaper},
	{"native_setRetransmitEndpoint", "(Ljava/lang/String;I)I", (void*)mp_setRetransmitEndpoint},
	{"native_pullBatteryData", "(Landroid/os/Parcel;)I", (void*)mp_pullBatteryData},
	{"setParameter", "(ILandroid/os/Parcel;)Z", (void*)mp_falseIntObj},
};

/* one method at a time: a method this Android lacks (or declares
 * differently) is skipped, not the whole table */
static int register_each(JNIEnv* env, jclass c, const JNINativeMethod* m, int n) {
	int ok = 0;
	for (int i = 0; i < n; i++) {
		if ((*env)->RegisterNatives(env, c, &m[i], 1) == 0)
			ok++;
		else {
			(*env)->ExceptionClear(env);
			LOGW("MediaPlayer.%s%s: not registered", m[i].name, m[i].signature);
		}
	}
	return ok;
}

JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* reserved) {
	(void)reserved;
	JNIEnv* env;
	g_vm = vm;
	if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK)
		return -1;
	jclass c = (*env)->FindClass(env, "android/media/MediaPlayer");
	if (!c) {
		(*env)->ExceptionClear(env);
		return JNI_VERSION_1_6;
	}
	g_mpClass = (jclass)(*env)->NewGlobalRef(env, c);
	g_context = (*env)->GetFieldID(env, c, "mNativeContext", "J");
	g_postEvent = (*env)->GetStaticMethodID(env, c, "postEventFromNative",
											"(Ljava/lang/Object;IIILjava/lang/Object;)V");
	jclass parcel = (*env)->FindClass(env, "android/os/Parcel");
	g_parcelWriteInt = parcel ? (*env)->GetMethodID(env, parcel, "writeInt", "(I)V") : NULL;
	if (!g_context || !g_postEvent || !g_parcelWriteInt) {
		(*env)->ExceptionClear(env);
		LOGW("MediaPlayer is not the one this library knows");
		return JNI_VERSION_1_6;
	}
	int n = (int)(sizeof(g_methods) / sizeof(g_methods[0]));
	int ok = register_each(env, c, g_methods, n);
	LOGI("MediaPlayer on XenevaOS sound: %d of %d methods", ok, n);
	return JNI_VERSION_1_6;
}
