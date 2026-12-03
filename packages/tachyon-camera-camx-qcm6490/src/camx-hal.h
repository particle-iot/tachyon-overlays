/*
 * camx-hal.h - CamX HAL3 ABI and shared helpers for the Tachyon smoke-test
 * clients (camx-enum, camx-capture) and the V4L2 bridge (camx-v4l2-bridge).
 *
 * The vendor headers are C++ and drag in Android build glue, so the structures
 * below are POD equivalents checked against the originals with static asserts:
 * a layout change fails the build rather than corrupting memory at runtime.
 *
 * Header-only on purpose. Each tool is a single translation unit, so the
 * static definitions cost nothing and the alternative - a shared .c plus a
 * build system to link it - buys nothing at this size.
 */
#ifndef CAMX_HAL_H
#define CAMX_HAL_H

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/ioctl.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <linux/videodev2.h>

#define HAL_PATH            "/usr/lib/hw/camera.qcom.so"
#define HARDWARE_MODULE_TAG 0x48574d54u   /* 'HWMT' */
#define DMA_HEAP            "/dev/dma_heap/system"

/* ---- dma-heap uapi (avoid depending on kernel headers) ---- */
struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};
_Static_assert(sizeof(struct dma_heap_allocation_data) == 24, "dma_heap uapi mismatch");
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0, struct dma_heap_allocation_data)

/*
 * The system heap is cached, so a CPU mapping is not coherent with what the
 * ISP wrote until the buffer is synced. Skipping this reads stale lines and
 * a perfectly good frame looks uniformly black.
 */
struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_SYNC_READ   (1 << 0)
#define DMA_BUF_SYNC_START  (0 << 2)
#define DMA_BUF_SYNC_END    (1 << 2)
#define DMA_BUF_IOCTL_SYNC  _IOW('b', 0, struct dma_buf_sync)

/* ---- Android hw_module_t / camera_module_t (verified against HMI) ---- */
struct hw_module {
	uint32_t tag;
	uint16_t module_api_version, hal_api_version;
	const char *id, *name, *author;
	void *methods, *dso;
	uint64_t reserved[25];
};
_Static_assert(sizeof(struct hw_module) == 248, "hw_module_t layout changed");

struct hw_device;
struct hw_module_methods {
	int (*open)(const struct hw_module *m, const char *id, struct hw_device **d);
};

struct camera_info {
	int facing, orientation;
	uint32_t device_version;
	const void *static_camera_characteristics;
	int resource_cost;
	char **conflicting_devices;
	size_t conflicting_devices_length;
};

struct camera_module {
	struct hw_module common;
	int (*get_number_of_cameras)(void);
	int (*get_camera_info)(int id, struct camera_info *info);
	int (*set_callbacks)(const void *cb);
	void (*get_vendor_tag_ops)(void *ops);
	int (*open_legacy)(const struct hw_module *m, const char *id, uint32_t v,
			   struct hw_device **d);
	int (*set_torch_mode)(const char *id, int on);
	int (*init)(void);
};
_Static_assert(offsetof(struct camera_module, get_number_of_cameras) == 248, "bad offset");

/* ---- camera3 ---- */
struct hw_device {
	uint32_t tag;
	uint32_t version;
	struct hw_module *module;
	uint64_t reserved[12];
	int (*close)(struct hw_device *d);
};

struct camera3_stream {
	int stream_type;
	uint32_t width, height;
	int format;
	uint32_t usage, max_buffers;
	void *priv;
	int data_space;
	int rotation;
	const char *physical_camera_id;
	void *reserved[6];
};

struct camera3_stream_configuration {
	uint32_t num_streams;
	struct camera3_stream **streams;
	uint32_t operation_mode;
	const void *session_parameters;
};

struct camera3_stream_buffer {
	struct camera3_stream *stream;
	void **buffer;            /* buffer_handle_t*  = native_handle** */
	int status;
	int acquire_fence, release_fence;
};

struct camera3_capture_request {
	uint32_t frame_number;
	const void *settings;
	struct camera3_stream_buffer *input_buffer;
	uint32_t num_output_buffers;
	const struct camera3_stream_buffer *output_buffers;
	uint32_t num_physcam_settings;
	const char **physcam_id;
	const void **physcam_settings;
};

struct camera3_capture_result {
	uint32_t frame_number;
	const void *result;
	uint32_t num_output_buffers;
	const struct camera3_stream_buffer *output_buffers;
	const struct camera3_stream_buffer *input_buffer;
	uint32_t partial_result;
	uint32_t num_physcam_metadata;
	const char **physcam_ids;
	const void **physcam_metadata;
};

struct camera3_callback_ops {
	void (*process_capture_result)(const struct camera3_callback_ops *cb,
				       const struct camera3_capture_result *r);
	void (*notify)(const struct camera3_callback_ops *cb, const void *msg);
	int  (*request_stream_buffers)(const struct camera3_callback_ops *cb,
				       const void *in, void *out);
	void (*return_stream_buffers)(const struct camera3_callback_ops *cb,
				      uint32_t n, const struct camera3_stream_buffer *b);
};

struct camera3_device_ops {
	int  (*initialize)(const struct hw_device *d, const struct camera3_callback_ops *cb);
	int  (*configure_streams)(const struct hw_device *d,
				  struct camera3_stream_configuration *cfg);
	int  (*construct_default_request_settings_unused)(const struct hw_device *d, int type);
	const void *(*construct_default_request_settings)(const struct hw_device *d, int type);
	int  (*process_capture_request)(const struct hw_device *d,
					struct camera3_capture_request *req);
};

struct camera3_device {
	struct hw_device common;
	struct camera3_device_ops *ops;
	void *priv;
};

/* ---- gralloc private_handle_t, POD equivalent ---- */
struct native_handle {
	int version, numFds, numInts;
};

struct priv_handle {
	int version, numFds, numInts;          /* native_handle_t */
	int fd, fd_metadata;
	int magic, flags, width, height;
	int unaligned_width, unaligned_height;
	int format, buffer_type;
	unsigned int layer_count;
	uint64_t id, usage;
	unsigned int size, offset, offset_metadata;
	uint64_t base, base_metadata, gpuaddr;
};
_Static_assert(sizeof(struct priv_handle) == 112, "private_handle_t layout changed");
#define PRIV_MAGIC 0x676d736d /* 'gmsm' */

/*
 * The ISP needs a request applied before every SOF. Submitting a single
 * request makes it bubble at the first EPOCH ("No available request for
 * Apply"), so keep NBUF requests in flight and hand back each buffer as
 * soon as its result arrives. Dumping a late frame also gives 3A time to
 * converge - the first frames come out black regardless of the pipeline.
 */
#define NBUF         6
#define TARGET_FRAME 200

/*
 * NV12 out of the IPE is not packed: the luma plane is padded to an aligned
 * number of scanlines and chroma starts there, not at width*height. Measured
 * on this target: 1280x720 puts chroma at row 768 = align(720, 64), while
 * 1280x960 needs no padding. Sizing the buffer as width*height*3/2 both
 * truncates the chroma plane and makes the HAL return the buffer with
 * CAMERA3_BUFFER_STATUS_ERROR.
 */
#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((a) - 1))

struct slot {
	int    fd;
	size_t size;
	void  *map;                       /* kept mapped in streaming mode */
	struct priv_handle ph;
	void  *handle;                    /* buffer_handle_t; &handle is what HAL takes */
	struct camera3_stream_buffer sb;
};
static struct slot g_slots[NBUF];

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static int g_ready[NBUF];                 /* slot index -> result arrived */
static uint32_t g_ready_frame[NBUF];
static int g_ready_status[NBUF], g_ready_fence[NBUF];
static int g_nready;

/*
 * A release fence, when the HAL hands one back, is an owned fd: the buffer
 * contents are undefined until it signals and the fd leaks unless we close it.
 * CamX returns -1 here in practice - it completes synchronously - but a plain
 * "-1 means nothing to do" is the only part of that worth relying on.
 */
__attribute__((unused)) static void consume_release_fence(int fd)
{
	if (fd < 0)
		return;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int rc;
	do {
		rc = poll(&pfd, 1, 2000);
	} while (rc < 0 && errno == EINTR);
	if (rc == 0)
		fprintf(stderr, "release fence %d still unsignalled after 2s\n", fd);
	else if (rc < 0)
		perror("poll(release_fence)");
	close(fd);
}

/* Optional per-result metadata hook; the bridge sets it to trace AF. */
static void (*g_result_meta_hook)(uint32_t frame, const void *meta);

/*
 * TACHYON_LATENCY=1: time from start of exposure (the SHUTTER timestamp) to
 * the result callback that hands back the buffer - the camera's share of
 * glass-to-glass latency. CamX declares android.sensor.info.timestampSource
 * REALTIME, so SHUTTER is on CLOCK_BOOTTIME. The two callbacks may come in
 * either order: each notes its half by frame number and the later one
 * completes the sample. Only buffers readable at once count (status OK, no
 * release fence). All of it under g_lock.
 */
#define LAT_RING 64
static struct lat_slot {
	uint32_t frame;
	int done;
	uint64_t shutter_ns, result_ns;
} g_lat[LAT_RING];
static int g_lat_on;
static pthread_once_t g_lat_once = PTHREAD_ONCE_INIT;
static double g_lat_sum, g_lat_min = 1e9, g_lat_max;
static unsigned g_lat_n;

static uint64_t clock_ns(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void lat_init(void) { g_lat_on = getenv("TACHYON_LATENCY") != NULL; }

static int lat_enabled(void)
{
	pthread_once(&g_lat_once, lat_init);
	return g_lat_on;
}

/* Called with g_lock held, with one half of a frame's sample (the other 0). */
static void lat_note(uint32_t frame, uint64_t shutter_ns, uint64_t result_ns)
{
	struct lat_slot *s = &g_lat[frame % LAT_RING];
	if (s->frame != frame)
		*s = (struct lat_slot){ .frame = frame };
	if (shutter_ns)
		s->shutter_ns = shutter_ns;
	if (result_ns && !s->result_ns)
		s->result_ns = result_ns;
	if (s->done || !s->shutter_ns || !s->result_ns)
		return;
	s->done = 1;
	int64_t d = (int64_t)(s->result_ns - s->shutter_ns);
	if (d <= 0 || d > 5000000000ll) {
		static int warned;
		if (!warned) {
			warned = 1;
			fprintf(stderr, "latency: shutter->result of %.1f ms, SHUTTER not on CLOCK_BOOTTIME?"
				" Such frames are skipped\n", d / 1e6);
		}
		return;
	}
	double ms = d / 1e6;
	g_lat_sum += ms; g_lat_n++;
	if (ms < g_lat_min) g_lat_min = ms;
	if (ms > g_lat_max) g_lat_max = ms;
	if (g_lat_n % 60 == 0) {
		fprintf(stderr, "latency shutter->result over %u frames: avg %.1f ms, min %.1f, max %.1f\n",
			g_lat_n, g_lat_sum / g_lat_n, g_lat_min, g_lat_max);
		g_lat_sum = 0; g_lat_n = 0; g_lat_min = 1e9; g_lat_max = 0;
	}
}

static void on_result(const struct camera3_callback_ops *cb,
		      const struct camera3_capture_result *r)
{
	(void)cb;
	if (r && r->result && g_result_meta_hook)
		g_result_meta_hook(r->frame_number, r->result);
	if (!r || r->num_output_buffers == 0)
		return;                   /* metadata-only partial result */
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < r->num_output_buffers; i++) {
		for (int k = 0; k < NBUF; k++) {
			if (r->output_buffers[i].buffer == &g_slots[k].handle) {
				g_ready[k] = 1;
				g_ready_frame[k] = r->frame_number;
				g_ready_status[k] = r->output_buffers[i].status;
				g_ready_fence[k] = r->output_buffers[i].release_fence;
				g_nready++;
				if (lat_enabled() && r->output_buffers[i].status == 0 &&
				    r->output_buffers[i].release_fence < 0)
					lat_note(r->frame_number, 0, clock_ns(CLOCK_BOOTTIME));
			}
		}
	}
	pthread_cond_signal(&g_cond);
	pthread_mutex_unlock(&g_lock);
}
struct camera3_notify_msg {
	int type;                         /* 1 = ERROR, 2 = SHUTTER */
	union {
		struct { uint32_t frame_number; struct camera3_stream *stream; int code; } error;
		struct { uint32_t frame_number; uint64_t timestamp; } shutter;
	} m;
};

static void on_notify(const struct camera3_callback_ops *cb, const void *msg)
{
	(void)cb;
	const struct camera3_notify_msg *n = msg;
	if (n && n->type == 2) {
		if (lat_enabled()) {
			pthread_mutex_lock(&g_lock);
			lat_note(n->m.shutter.frame_number, n->m.shutter.timestamp, 0);
			pthread_mutex_unlock(&g_lock);
		}
		return;
	}
	if (!n || n->type != 1)
		return;
	static const char *code[] = { "?", "DEVICE", "REQUEST", "RESULT", "BUFFER" };
	int c = n->m.error.code;
	fprintf(stderr, "  NOTIFY ERROR frame %u code %d (%s) stream %p\n",
		n->m.error.frame_number, c,
		(c >= 1 && c <= 4) ? code[c] : "?", (void *)n->m.error.stream);
}

__attribute__((unused)) static int dma_alloc(size_t len)
{
	int heap = open(DMA_HEAP, O_RDONLY | O_CLOEXEC);
	if (heap < 0) { perror("open dma_heap"); return -1; }
	struct dma_heap_allocation_data d = { .len = len, .fd_flags = O_RDWR | O_CLOEXEC };
	if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &d) < 0) { perror("DMA_HEAP_ALLOC"); close(heap); return -1; }
	close(heap);
	return (int)d.fd;
}

/*
 * ---- camera_metadata blob layout ----
 *
 * construct_default_request_settings() hands back a read-only blob. Rather
 * than link libcamera_metadata, walk the on-disk layout directly: a header,
 * an array of fixed-size entries at entries_start, and a data pool at
 * data_start. Values of 4 bytes or less live inline in the entry.
 *
 * Only values of already-present entries are patched, never the entry count,
 * so the blob never has to grow and its offsets all stay valid.
 */
struct cam_meta {
	uint32_t size, version, flags;
	uint32_t entry_count, entry_capacity;
	uint32_t entries_start;
	uint32_t data_count, data_capacity;
	uint32_t data_start;
	uint32_t padding;
	uint64_t vendor_id;
};

struct cam_meta_entry {
	uint32_t tag;
	uint32_t count;
	union { uint32_t offset; uint8_t value[4]; } data;
	uint8_t  type;
	uint8_t  reserved[3];
};
_Static_assert(sizeof(struct cam_meta_entry) == 16, "metadata entry layout");

__attribute__((unused)) static const char *meta_type_name(uint8_t t)
{
	static const char *n[] = { "byte", "int32", "float", "int64", "double", "rational" };
	return t < 6 ? n[t] : "?";
}
static const uint8_t meta_type_size[] = { 1, 4, 4, 8, 8, 8 };

static struct cam_meta_entry *meta_entries(const void *blob)
{
	const struct cam_meta *m = blob;
	return (struct cam_meta_entry *)((uint8_t *)blob + m->entries_start);
}

/* Where an entry's payload actually lives: inline for <=4 bytes, else pool. */
static uint8_t *meta_payload(void *blob, struct cam_meta_entry *e)
{
	const struct cam_meta *m = blob;
	size_t bytes = (size_t)e->count * meta_type_size[e->type < 6 ? e->type : 0];
	if (bytes <= 4)
		return e->data.value;
	return (uint8_t *)blob + m->data_start + e->data.offset;
}

__attribute__((unused)) static void meta_dump_n(const void *blob, uint32_t maxvals)
{
	const struct cam_meta *m = blob;
	printf("metadata: size=%u entries=%u/%u data=%u/%u entries@%u data@%u\n",
	       m->size, m->entry_count, m->entry_capacity,
	       m->data_count, m->data_capacity, m->entries_start, m->data_start);

	struct cam_meta_entry *e = meta_entries(blob);
	for (uint32_t i = 0; i < m->entry_count; i++) {
		if (e[i].type >= 6) { printf("  [%02u] tag=0x%08x BAD type %u\n", i, e[i].tag, e[i].type); continue; }
		uint8_t *p = meta_payload((void *)blob, &e[i]);
		printf("  [%02u] tag=0x%08x %-8s x%-3u ", i, e[i].tag, meta_type_name(e[i].type), e[i].count);
		for (uint32_t k = 0; k < e[i].count && k < maxvals; k++) {
			switch (e[i].type) {
			case 0: printf("%u ",   ((uint8_t  *)p)[k]); break;
			case 1: printf("%d ",   ((int32_t  *)p)[k]); break;
			case 2: printf("%g ",   ((float    *)p)[k]); break;
			case 3: printf("%lld ", (long long)((int64_t *)p)[k]); break;
			case 4: printf("%g ",   ((double   *)p)[k]); break;
			case 5: printf("%d/%d ", ((int32_t *)p)[2*k], ((int32_t *)p)[2*k+1]); break;
			}
		}
		if (e[i].count > maxvals) printf("...");
		printf("\n");
	}
}

/*
 * Patch value[0] of an existing entry. Returns 0 on success, -1 if absent.
 *
 * Takes the value as a double so FLOAT entries can be set too - manual focus
 * (ANDROID_LENS_FOCUS_DISTANCE) is a float, and without it the lens can only
 * be driven by the AF algorithm.
 */
__attribute__((unused)) static int meta_set(void *blob, uint32_t tag, double val)
{
	struct cam_meta *m = blob;
	struct cam_meta_entry *e = meta_entries(blob);
	for (uint32_t i = 0; i < m->entry_count; i++) {
		if (e[i].tag != tag || e[i].type >= 6)
			continue;
		uint8_t *p = meta_payload(blob, &e[i]);
		switch (e[i].type) {
		case 0: *(uint8_t *)p = (uint8_t)val;  break;
		case 1: *(int32_t *)p = (int32_t)val;  break;
		case 2: *(float *)p   = (float)val;    break;
		case 3: *(int64_t *)p = (int64_t)val;  break;
		case 4: *(double *)p  = val;           break;
		default: return -1;
		}
		printf("  meta_set tag=0x%08x (%s) = %g\n",
		       tag, meta_type_name(e[i].type), val);
		return 0;
	}
	fprintf(stderr, "  meta_set tag=0x%08x NOT PRESENT\n", tag);
	return -1;
}

/* Read value[0] of an entry as a double. Returns 0 on success, -1 if absent. */
__attribute__((unused)) static int meta_get(const void *blob, uint32_t tag, double *val)
{
	const struct cam_meta *m = blob;
	struct cam_meta_entry *e = meta_entries(blob);
	for (uint32_t i = 0; i < m->entry_count; i++) {
		if (e[i].tag != tag || e[i].type >= 6)
			continue;
		const uint8_t *p = meta_payload((void *)blob, &e[i]);
		switch (e[i].type) {
		case 0: *val = *(const uint8_t *)p;  return 0;
		case 1: *val = *(const int32_t *)p;  return 0;
		case 2: *val = *(const float *)p;    return 0;
		case 3: *val = (double)*(const int64_t *)p; return 0;
		case 4: *val = *(const double *)p;   return 0;
		default: return -1;
		}
	}
	return -1;
}

/* As add_camera_metadata_entry(): payloads over 4 bytes go to the data pool,
 * padded to 8; the sorted flag is cleared, as readers binary-search it. */
#define META_FLAG_SORTED 1u
static int meta_append(void *blob, uint32_t tag, int type, const void *src, uint32_t n)
{
	struct cam_meta *m = blob;
	if (type < 0 || type >= 6 || n == 0)
		return -1;
	size_t sz = (size_t)n * meta_type_size[type];
	size_t pool = sz <= 4 ? 0 : ALIGN_UP(sz, 8);
	uint32_t off = ALIGN_UP(m->data_count, 8);
	if (m->entry_count >= m->entry_capacity || (pool && off + pool > m->data_capacity)) {
		fprintf(stderr, "  meta_add tag=0x%08x NO ROOM (entries %u/%u, data %u/%u)\n",
		        tag, m->entry_count, m->entry_capacity, m->data_count, m->data_capacity);
		return -1;
	}
	struct cam_meta_entry *e = meta_entries(blob) + m->entry_count;
	memset(e, 0, sizeof(*e));
	e->tag   = tag;
	e->count = n;
	e->type  = (uint8_t)type;
	uint8_t *p = e->data.value;
	if (pool) {
		e->data.offset = off;
		p = (uint8_t *)blob + m->data_start + off;
		memset(p, 0, pool);
		m->data_count = off + pool;
	}
	memcpy(p, src, sz);
	m->entry_count++;
	m->flags &= ~META_FLAG_SORTED;
	return 0;
}

/* Append a tag the default request does not carry (vendor tags). */
__attribute__((unused)) static int meta_add(void *blob, uint32_t tag, int type, double val)
{
	union { uint8_t b; int32_t i; float f; int64_t l; double d; } u;
	switch (type) {
	case 0: u.b = (uint8_t)val; break;
	case 1: u.i = (int32_t)val; break;
	case 2: u.f = (float)val;   break;
	case 3: u.l = (int64_t)val; break;
	case 4: u.d = val;          break;
	default: return -1;
	}
	if (meta_append(blob, tag, type, &u, 1) != 0)
		return -1;
	const struct cam_meta *m = blob;
	printf("  meta_add tag=0x%08x (%s) = %g  [entry %u/%u]\n",
	       tag, meta_type_name(type), val, m->entry_count, m->entry_capacity);
	return 0;
}

/* Set a float array tag, e.g. manual white-balance gains (R, G, B): patched
 * in place if the request carries it as float[n], appended if it does not
 * carry it at all - never a second entry, which readers would not see. Any
 * other entry under the tag is refused. */
__attribute__((unused)) static int meta_put_floats(void *blob, uint32_t tag, const float *v, int n)
{
	struct cam_meta *m = blob;
	struct cam_meta_entry *e = meta_entries(blob);
	const char *how = "meta_add";
	if (n <= 0)
		return -1;
	uint32_t i = 0;
	while (i < m->entry_count && e[i].tag != tag)
		i++;
	if (i < m->entry_count) {
		if (e[i].type != 2 || e[i].count != (uint32_t)n) {
			fprintf(stderr, "  meta_put tag=0x%08x: request has it as %s x%u, not float x%d\n",
			        tag, meta_type_name(e[i].type), e[i].count, n);
			return -1;
		}
		memcpy(meta_payload(blob, &e[i]), v, (size_t)n * sizeof(float));
		how = "meta_set";
	} else if (meta_append(blob, tag, 2, v, (uint32_t)n) != 0) {
		return -1;
	}
	printf("  %s tag=0x%08x (float[%d]) =", how, tag, n);
	for (int k = 0; k < n; k++) printf(" %g", v[k]);
	printf("\n");
	return 0;
}


/*
 * ---- per-result readout ----
 * CamX delivers each result's metadata in partial callbacks on its own
 * thread. The values the loops below steer by are copied out under one lock,
 * so the main thread never pairs one frame's ISO with another frame's number.
 */
#define TAG_SENSOR_EXPOSURE_TIME  0x000e0000u   /* int64 ns */
#define TAG_SENSOR_FRAME_DURATION 0x000e0001u   /* int64 ns */
#define TAG_SENSOR_SENSITIVITY    0x000e0002u   /* int32 ISO */

static struct result_info {
	int      have;
	uint32_t frame;                 /* the result the ISO came from */
	double   iso;
} g_result;
static pthread_mutex_t g_result_lock = PTHREAD_MUTEX_INITIALIZER;

static void result_record(uint32_t frame, const void *meta)
{
	double iso;
	if (meta_get(meta, TAG_SENSOR_SENSITIVITY, &iso) != 0)
		return;
	pthread_mutex_lock(&g_result_lock);
	g_result = (struct result_info){ 1, frame, iso };
	pthread_mutex_unlock(&g_result_lock);
}

__attribute__((unused)) static struct result_info result_get(void)
{
	pthread_mutex_lock(&g_result_lock);
	struct result_info r = g_result;
	pthread_mutex_unlock(&g_result_lock);
	return r;
}


/*
 * ---- long-exposure preference ----
 *
 * The borrowed tuning's AE keeps exposure near one mains period and makes up
 * the rest with gain (ISO ~290 indoors), which noise reduction smears into a
 * painted look. With the iso_exp_priority tags the exposure is set here and
 * AE only picks the gain; this loop moves the exposure so that gain stays
 * between EXPO_ISO_LOW and EXPO_ISO_HIGH. Exposures are whole mains periods,
 * so lights do not band. Under one period they are continuous: the loop goes
 * there only once the gain is at its floor, as AE itself would, or when the
 * cap is under one period.
 */
#define TAG_ISO_EXP_PRIORITY_VALUE  0x80040000u  /* int64: exposure ns */
#define TAG_ISO_EXP_PRIORITY_SELECT 0x80040002u  /* int32: 1 = exposure */
#define TAG_SHARPNESS_STRENGTH      0x80020000u  /* int32 0..6 */
#define EXPO_ISO_HIGH 125.0
#define EXPO_ISO_LOW   70.0
#define EXPO_ISO_FLOOR 60.0          /* gain at its floor: the sensors bottom out at ISO 54 */
#define EXPO_ISO_AIM  100.0
#define EXPO_SETTLE_FRAMES 20        /* AE's first frames are not converged */
#define EXPO_RESETTLE_FRAMES 6       /* a change reaches the sensor, AE re-settles */
#define EXPO_REVERSE_MS  2000        /* before a move may undo the last */
#define EXPO_MIN_MS    0.1

static struct {
	int      enabled, last_dir;
	double   band_ms, max_ms, cur_ms;
	uint32_t wait_until;             /* first result shot with cur_ms */
	uint64_t moved_ns;
} g_expo;

/*
 * The exposure to move to for a measured ISO, or cur. The candidates are the
 * whole periods either side of the ideal exposure (the ideal itself below one
 * period); one is taken only if the ISO it predicts would not call for the
 * opposite move straight away, so the loop cannot bounce between two steps.
 */
static double expo_next(double cur, double iso)
{
	double band = g_expo.band_ms;
	double want = cur * iso / EXPO_ISO_AIM;
	if (want > g_expo.max_ms) want = g_expo.max_ms;
	if (want < EXPO_MIN_MS)   want = EXPO_MIN_MS;
	/* Under one period the lights band. Leave one period only once the gain
	 * is at its floor, and come back as soon as the gain there is in range:
	 * 10 ms at ISO 65 stays, 6.5 ms at ISO 140 goes to 10 ms, not 9.1. */
	if (want < band && band <= g_expo.max_ms + 1e-6) {
		if (cur >= band && iso >= EXPO_ISO_FLOOR)
			return cur;
		if (want > cur && iso * cur / band >= EXPO_ISO_LOW)
			want = band;
	}
	double cand[2] = { want, want };
	if (want >= band) {
		double n = (double)(long)(want / band);
		cand[0] = n * band;
		cand[1] = (n + 1) * band;
	}
	int up = want > cur;
	double best = cur, best_err = 0;
	for (int i = 0; i < 2; i++) {
		double e = cand[i], pred = iso * cur / e;
		if (e > g_expo.max_ms + 1e-6 || (up ? e <= cur : e >= cur))
			continue;
		if (up ? pred < EXPO_ISO_LOW : pred > EXPO_ISO_HIGH)
			continue;
		double err = pred > EXPO_ISO_AIM ? pred / EXPO_ISO_AIM : EXPO_ISO_AIM / pred;
		if (best == cur || err < best_err) {
			best = e;
			best_err = err;
		}
	}
	return best;
}

/* Patch the tag if the request already carries it, append it otherwise. */
__attribute__((unused)) static int meta_put(void *blob, uint32_t tag, int type, double val)
{
	struct cam_meta *m = blob;
	struct cam_meta_entry *e = meta_entries(blob);
	for (uint32_t i = 0; i < m->entry_count; i++)
		if (e[i].tag == tag)
			return meta_set(blob, tag, val);
	return meta_add(blob, tag, type, val);
}

/* max_ms: longest exposure; band_ms: mains half-period - 10 for 50 Hz, 8.333
 * for 60 Hz; frame_ms: the stream's frame time. A longer exposure than the
 * frame does not get clamped: CamX stretches the frame and the rate drops
 * (measured 40 ms -> 24.6 fps), so the cap stays under the frame time.
 * Returns -1, saying why, with the request untouched when it cannot take
 * the exposure over. */
__attribute__((unused)) static int expo_init(void *settings, double max_ms, double band_ms,
                                             double frame_ms)
{
	static const struct { uint32_t tag; uint8_t type; } tags[2] = {
		{ TAG_ISO_EXP_PRIORITY_SELECT, 1 /* int32 */ },
		{ TAG_ISO_EXP_PRIORITY_VALUE,  3 /* int64 */ },
	};
	const struct cam_meta *m = settings;
	const struct cam_meta_entry *e = meta_entries(settings);
	if (max_ms > frame_ms - 1)
		max_ms = frame_ms - 1;
	if (!(max_ms >= EXPO_MIN_MS)) {
		fprintf(stderr, "exposure preference: cap %g ms is under %g ms, leaving AE alone\n",
		        max_ms, EXPO_MIN_MS);
		return -1;
	}
	/* Both tags or neither, never half a setting. A tag the request already
	 * carries is patched, so it must be there once and of the type written;
	 * a missing one is appended, so there must be room for it. */
	uint32_t add_entries = 0, add_data = 0;
	for (int t = 0; t < 2; t++) {
		int n = 0;
		for (uint32_t i = 0; i < m->entry_count; i++) {
			if (e[i].tag != tags[t].tag)
				continue;
			if (++n > 1) {
				fprintf(stderr, "exposure preference: request carries tag 0x%08x twice, "
				        "leaving AE alone\n", tags[t].tag);
				return -1;
			}
			if (e[i].type != tags[t].type || e[i].count != 1) {
				fprintf(stderr, "exposure preference: request carries tag 0x%08x as %s x%u, "
				        "not %s x1, leaving AE alone\n", tags[t].tag, meta_type_name(e[i].type),
				        e[i].count, meta_type_name(tags[t].type));
				return -1;
			}
		}
		if (!n) {
			add_entries++;
			if (meta_type_size[tags[t].type] > 4)
				add_data += ALIGN_UP(meta_type_size[tags[t].type], 8);
		}
	}
	if (m->entry_count + add_entries > m->entry_capacity ||
	    (add_data && ALIGN_UP(m->data_count, 8) + add_data > m->data_capacity)) {
		fprintf(stderr, "exposure preference: no room in the request for its tags, "
		        "leaving AE alone\n");
		return -1;
	}
	g_expo.band_ms = band_ms;
	g_expo.max_ms  = max_ms >= band_ms ? (double)(int)(max_ms / band_ms) * band_ms : max_ms;
	g_expo.cur_ms  = 2 * band_ms < g_expo.max_ms ? 2 * band_ms : g_expo.max_ms;
	meta_put(settings, TAG_ISO_EXP_PRIORITY_SELECT, 1, 1);
	meta_put(settings, TAG_ISO_EXP_PRIORITY_VALUE, 3, g_expo.cur_ms * 1e6);
	g_expo.wait_until = EXPO_SETTLE_FRAMES;
	g_expo.enabled = 1;
	printf("exposure preference: cap %.1f ms in %.2f ms steps, start %.1f ms\n",
	       g_expo.max_ms, band_ms, g_expo.cur_ms);
	return 0;
}

/* Call once per frame before resubmitting; next_frame is the frame number the
 * next request will carry. Returns 1 when it changed the exposure. */
__attribute__((unused)) static int expo_step(void *settings, uint32_t next_frame)
{
	if (!g_expo.enabled)
		return 0;
	struct result_info r = result_get();
	if (!r.have || (int32_t)(r.frame - g_expo.wait_until) < 0)
		return 0;                       /* still the old exposure */
	if (r.iso >= EXPO_ISO_LOW && r.iso <= EXPO_ISO_HIGH)
		return 0;
	double want = expo_next(g_expo.cur_ms, r.iso);
	if (want == g_expo.cur_ms)
		return 0;
	/*
	 * Undoing the last move waits EXPO_REVERSE_MS, so a reading that did not
	 * follow the exposure cannot make the loop hunt - unless the gain is at
	 * the floor or above twice EXPO_ISO_HIGH: then the scene itself changed.
	 */
	int dir = want > g_expo.cur_ms ? 1 : -1;
	int clear = r.iso < EXPO_ISO_FLOOR || r.iso > 2 * EXPO_ISO_HIGH;
	uint64_t now = clock_ns(CLOCK_MONOTONIC);
	if (dir == -g_expo.last_dir && !clear &&
	    now - g_expo.moved_ns < EXPO_REVERSE_MS * 1000000ull)
		return 0;
	printf("exposure %.2f -> %.2f ms (ISO was %.0f)\n", g_expo.cur_ms, want, r.iso);
	fflush(stdout);
	g_expo.cur_ms = want;
	g_expo.last_dir = dir;
	g_expo.moved_ns = now;
	meta_set(settings, TAG_ISO_EXP_PRIORITY_VALUE, want * 1e6);
	g_expo.wait_until = next_frame + EXPO_RESETTLE_FRAMES;
	return 1;
}

/*
 * For a client that stops calling expo_step() while it requests frames only
 * now and then (the bridge with nobody watching): call this when full rate
 * resumes, before requesting next_frame. The results still in flight were
 * requested at the slow rate, where AE lags, so the loop waits for frames
 * requested at full rate, with the same allowance as after a move.
 */
__attribute__((unused)) static void expo_resume(uint32_t next_frame)
{
	g_expo.wait_until = next_frame + EXPO_RESETTLE_FRAMES;
}


/*
 * ---- colour and tone ----
 *
 * On the borrowed tuning the IMX219 picture is washed out (darkest 1% at luma
 * 47, mean chroma 4.7). Qualcomm's vendor controls fix it without touching
 * the tuning: saturation (0..10; the request template carries 5), contrast
 * level and LTM dynamic contrast (-100..100, local contrast, i.e. de-haze).
 * 6/6/15 took that black to ~30 with nothing crushed; contrast is the one that
 * crushes shadows when pushed.
 *
 * Contrast and LTM are not in the template, and leaving them out is the
 * tuning's own. LTM 0 measures the same. Contrast 0 is ignored by CamX (1..10
 * are the levels), and 5 is not neutral: on the IMX219 it lifted the darkest
 * 1% from luma 35 to 40, where 6 matched the tuning's own.
 */
#define TAG_CONTRAST_LEVEL     0x80030000u  /* int32 1..10 */
#define TAG_SATURATION         0x80a30000u  /* int32 0..10 */
#define TAG_LTM_DYN_CONTRAST   0x805d0000u  /* float -100..100 */


/*
 * ---- low-light ramp for sharpening and local contrast ----
 *
 * Sharpening and LTM that clear haze in good light turn noise into grain at
 * high gain (ISO ~1090: noise 7.3 at sharpness 6 / LTM 30, 3.6 at 2 / 0, no
 * detail lost). So both follow the gain: the configured values up to
 * TONE_ISO_LO, the low-light values from TONE_ISO_HI, linear in between. ISO
 * is smoothed and changes are TONE_HOLD frames apart, so nothing pumps.
 */
#define TONE_ISO_LO 250.0
#define TONE_ISO_HI 800.0
#define TONE_HOLD   15

static struct {
	int      enabled;
	int      ctl_sharp, ctl_ltm;
	double   sharp_b, sharp_d, sharp_cur;
	double   ltm_b, ltm_d, ltm_cur;
	double   iso_avg;
	uint32_t next_ok, last_frame, from;
} g_tone;

/* sharp_d < 0 / ltm_d == TONE_UNSET leaves that control fixed, and so does a
 * low-light value equal to the bright one - the only way to say "no LTM ramp"
 * with a number, as every LTM value is a valid target. The bright values must
 * already be in the request; LTM is added if it is not. */
#define TONE_UNSET (-1000.0)
#define TONE_ABS(x) ((x) < 0 ? -(x) : (x))
__attribute__((unused)) static int tone_init(void *settings, int sharp_b, int sharp_d,
                                             double ltm_b, double ltm_d)
{
	g_tone.ctl_sharp = sharp_b >= 0 && sharp_d >= 0 && sharp_d != sharp_b;
	g_tone.ctl_ltm   = ltm_d != TONE_UNSET && ltm_d != ltm_b;
	if (!g_tone.ctl_sharp && !g_tone.ctl_ltm)
		return 0;
	g_tone.sharp_b = g_tone.sharp_cur = sharp_b;
	g_tone.sharp_d = sharp_d;
	g_tone.ltm_b = g_tone.ltm_cur = ltm_b;
	g_tone.ltm_d = ltm_d;
	if (g_tone.ctl_ltm && meta_put(settings, TAG_LTM_DYN_CONTRAST, 2, ltm_b) != 0) {
		fprintf(stderr, "low-light ramp: no room in the request for the LTM tag, "
		        "LTM stays fixed\n");
		g_tone.ctl_ltm = 0;
	}
	g_tone.next_ok = EXPO_SETTLE_FRAMES;
	g_tone.enabled = g_tone.ctl_sharp || g_tone.ctl_ltm;
	printf("low-light ramp: ISO %.0f..%.0f, sharpness %s%d -> %d, LTM %s%.0f -> %.0f\n",
	       TONE_ISO_LO, TONE_ISO_HI,
	       g_tone.ctl_sharp ? "" : "(fixed) ", sharp_b, g_tone.ctl_sharp ? sharp_d : sharp_b,
	       g_tone.ctl_ltm ? "" : "(fixed) ", ltm_b, g_tone.ctl_ltm ? ltm_d : ltm_b);
	return 0;
}

/* Call once per frame before resubmitting. Returns 1 when it changed a value. */
__attribute__((unused)) static int tone_step(void *settings, uint32_t next_frame)
{
	if (!g_tone.enabled)
		return 0;
	struct result_info r = result_get();
	if (!r.have || r.frame == g_tone.last_frame || (int32_t)(r.frame - g_tone.from) < 0)
		return 0;
	g_tone.last_frame = r.frame;
	g_tone.iso_avg = g_tone.iso_avg > 0 ? 0.9 * g_tone.iso_avg + 0.1 * r.iso : r.iso;
	if ((int32_t)(r.frame - g_tone.next_ok) < 0)
		return 0;
	double t = (g_tone.iso_avg - TONE_ISO_LO) / (TONE_ISO_HI - TONE_ISO_LO);
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	int changed = 0;
	if (g_tone.ctl_sharp) {
		double want = g_tone.sharp_b + (g_tone.sharp_d - g_tone.sharp_b) * t;
		if (TONE_ABS(want - g_tone.sharp_cur) >= 0.75 || (t == 0 || t == 1)) {
			double v = (double)(long)(want + 0.5);
			if (v != g_tone.sharp_cur) {
				g_tone.sharp_cur = v;
				meta_set(settings, TAG_SHARPNESS_STRENGTH, v);
				changed = 1;
			}
		}
	}
	if (g_tone.ctl_ltm) {
		double want = g_tone.ltm_b + (g_tone.ltm_d - g_tone.ltm_b) * t;
		if (TONE_ABS(want - g_tone.ltm_cur) >= 4 || (t == 0 || t == 1)) {
			double v = 5.0 * (double)(long)(want / 5.0 + (want < 0 ? -0.5 : 0.5));
			if (t == 0) v = g_tone.ltm_b;
			if (t == 1) v = g_tone.ltm_d;
			if (v != g_tone.ltm_cur) {
				g_tone.ltm_cur = v;
				meta_set(settings, TAG_LTM_DYN_CONTRAST, v);
				changed = 1;
			}
		}
	}
	if (changed) {
		printf("low-light ramp: ISO ~%.0f -> sharpness %.0f, LTM %.0f\n",
		       g_tone.iso_avg, g_tone.sharp_cur, g_tone.ltm_cur);
		fflush(stdout);
		g_tone.next_ok = next_frame + TONE_HOLD;
	}
	return changed;
}

/* The ramp's counterpart of expo_resume(): slow-rate results stay out of the
 * ISO average, which starts over from the first frame requested at full rate
 * rather than carrying on from before the pause. */
__attribute__((unused)) static void tone_resume(uint32_t next_frame)
{
	g_tone.from = next_frame;
	g_tone.iso_avg = 0;
	g_tone.next_ok = next_frame + EXPO_RESETTLE_FRAMES;
}


/*
 * ---- AWB readout ----
 * What AWB decided: gains and colour temperature. Read-only; it tells a
 * tuning cast (AWB lands on the wrong gains) from a scene that is that colour.
 */
#define TAG_AWB_OUT_RGAIN 0x8014000bu   /* float */
#define TAG_AWB_OUT_GGAIN 0x8014000cu   /* float */
#define TAG_AWB_OUT_BGAIN 0x8014000du   /* float */
#define TAG_AWB_OUT_CCT   0x8014000eu   /* int32 kelvin */

static struct awb_info {
	int      have;
	uint32_t frame;                 /* the result these came from */
	double   r, b, cct;             /* R and B gains relative to G */
} g_awb;

static void awb_record(uint32_t frame, const void *meta)
{
	double r, g, b, cct;
	if (meta_get(meta, TAG_AWB_OUT_RGAIN, &r) || meta_get(meta, TAG_AWB_OUT_GGAIN, &g) ||
	    meta_get(meta, TAG_AWB_OUT_BGAIN, &b) || meta_get(meta, TAG_AWB_OUT_CCT, &cct) || g <= 0)
		return;
	pthread_mutex_lock(&g_result_lock);
	g_awb = (struct awb_info){ 1, frame, r / g, b / g, cct };
	pthread_mutex_unlock(&g_result_lock);
}

__attribute__((unused)) static struct awb_info awb_get(void)
{
	pthread_mutex_lock(&g_result_lock);
	struct awb_info a = g_awb;
	pthread_mutex_unlock(&g_result_lock);
	return a;
}

#endif /* CAMX_HAL_H */
