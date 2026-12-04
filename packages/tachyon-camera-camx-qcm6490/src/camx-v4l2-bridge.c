/*
 * camx-v4l2-bridge - feed CamX HAL3 frames into a v4l2loopback node.
 *
 * CamX exposes HAL3 only, so ordinary V4L2 consumers (ffmpeg, OpenCV,
 * GStreamer's v4l2src, PipeWire) cannot open the camera. This daemon pulls
 * frames from the HAL and writes them to a loopback output node, which those
 * consumers then see as a normal capture device.
 *
 * Costs, which is why it is opt-in and a separate package:
 *   - one resident process, roughly one core of an 8-core board
 *   - one extra copy per frame (de-stride + chroma swap)
 *   - the HAL3 camera is held open, so native clients cannot use it while
 *     this runs. CamX does not support opening a camera from two processes.
 *
 * Unlike camx-capture, this is long-running: it handles SIGTERM/SIGINT and
 * every exit goes through one teardown path, so systemd stop/restart leaves
 * the HAL in a state where the next open() succeeds.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -O2 -o camx-v4l2-bridge camx-v4l2-bridge.c -ldl -lpthread
 */
#include "camx-hal.h"
#include <signal.h>
#include <sys/stat.h>
#include <getopt.h>
#include <dirent.h>   /* walking /proc to spot a consumer on the sink */
#include <limits.h>   /* PATH_MAX */

/* Set from the signal handler; only ever written with a plain store. */
static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

/*
 * Configure a v4l2loopback node as an NV12 sink and return its fd.
 *
 * The device is opened by path, but the caller is expected to hand us a udev
 * symlink rather than /dev/videoN: loopback numbering is dynamic, and pinning
 * a number collides with whatever else claims video nodes on the board.
 *
 * The driver accepts a plain write() of one packed frame, so there is no
 * buffer negotiation on this side.
 */
/* Selected by --format; NV12 is what the loopback has always carried. */
static int g_fourcc = V4L2_PIX_FMT_NV12;
static const char *g_fourcc_name = "NV12";

/*
 * Idle throttling.
 *
 * The bridge runs from boot so the camera is there when someone opens it, and
 * left alone it costs a whole core the entire time - roughly 100% with nobody
 * watching. Two thirds of that is CamX: its worker threads run per capture
 * request, and this loop hands a buffer straight back after every frame, so
 * the HAL never gets a chance to be idle.
 *
 * Nothing about HAL3 requires that. Requests are submitted at whatever rate
 * the client wants, which is how a phone idles a preview. So when no consumer
 * has the node open, slow down: the pipeline keeps running and the node keeps
 * its capture capability, at a fraction of the work.
 *
 * It cannot stop entirely. With exclusive_caps=1 the node advertises capture
 * only once a frame has been written, so a bridge that idles to zero is a
 * camera nothing can discover.
 */
#define IDLE_FPS        2          /* while nobody is looking */
#define IDLE_AFTER_SEC  3          /* grace before slowing down */

/*
 * Continuous AF rescans only on a scene change, and a scan run at IDLE_FPS
 * mostly lands out of focus (4 of 5 starts on the bench), so the picture stayed
 * soft until someone waved at the lens. So AF is parked while idle - AUTO mode
 * with no trigger leaves the lens where it is - and switched back to
 * continuous when a consumer returns, which makes it scan once at full rate.
 * The first FULL_RATE_AFTER_START_SEC run at full rate for the initial scan.
 */
#define FULL_RATE_AFTER_START_SEC 20
#define TAG_AF_MODE               0x00010007  /* ANDROID_CONTROL_AF_MODE */
#define AF_MODE_AUTO              1
#define AF_MODE_CONTINUOUS        4           /* CONTINUOUS_PICTURE, the default */

/*
 * Anti-banding keeps exposures to whole periods of the mains light flicker.
 * auto detects 50 or 60 Hz; the option exists to force one where detection
 * picks wrong.
 */
#define TAG_AE_ANTIBANDING        0x00010000  /* ANDROID_CONTROL_AE_ANTIBANDING_MODE */
#define AE_ANTIBANDING_50HZ       1
#define AE_ANTIBANDING_60HZ       2
#define AE_ANTIBANDING_AUTO       3

/*
 * No camera to stream: the HAL enumerated none, or fewer than --camera asks
 * for. CamX enumerates only at startup, so a restart cannot change it; the
 * unit's RestartPreventExitStatus= keeps systemd from retrying.
 */
#define EXIT_NO_CAMERA 3

/* TACHYON_AF_DEBUG=1 logs each AF state change. */
#define TAG_AF_STATE              0x00010020  /* ANDROID_CONTROL_AF_STATE */

static void trace_af(uint32_t frame, const void *meta)
{
	static const char *name[] = { "INACTIVE", "PASSIVE_SCAN", "PASSIVE_FOCUSED",
		"ACTIVE_SCAN", "FOCUSED_LOCKED", "NOT_FOCUSED_LOCKED", "PASSIVE_UNFOCUSED" };
	static int last = -1;
	double st;

	if (meta_get(meta, TAG_AF_STATE, &st) != 0 || (int)st == last)
		return;
	last = (int)st;
	printf("af frame %u: %s\n", frame, last >= 0 && last < 7 ? name[last] : "?");
	fflush(stdout);
}

static int g_af_debug;

/* Every result's metadata passes here: AF tracing on request, and the
 * readouts the exposure loop and the status line use. */
static void result_hook(uint32_t frame, const void *meta)
{
	if (g_af_debug)
		trace_af(frame, meta);
	result_record(frame, meta);
	awb_record(frame, meta);
}

/*
 * Is anyone other than us holding the sink open?
 *
 * v4l2loopback publishes max_openers but not a current count, so this walks
 * /proc. At one check per second the cost does not register against the
 * per-frame work it is deciding about.
 */
static int sink_has_consumer(const char *sink_path)
{
	char target[PATH_MAX];
	ssize_t tn = readlink(sink_path, target, sizeof(target) - 1);
	if (tn < 0) return 1;   /* cannot tell - assume watched, never throttle blindly */
	target[tn] = '\0';

	/*
	 * The symlink resolves to /dev/videoN, and that absolute path is what
	 * /proc/<pid>/fd entries point at. udev writes it relative, so make it
	 * absolute. The name is a device node, far short of the buffer, but the
	 * length is checked rather than assumed.
	 */
	const char *node = target;
	static char abs[PATH_MAX];
	if (target[0] != '/') {
		if ((size_t)tn + sizeof("/dev/") > sizeof(abs)) return 1;
		memcpy(abs, "/dev/", 5);
		memcpy(abs + 5, target, (size_t)tn + 1);
		node = abs;
	}

	DIR *proc = opendir("/proc");
	if (!proc) return 1;

	const pid_t self = getpid();
	int found = 0;
	struct dirent *de;
	while (!found && (de = readdir(proc))) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
		pid_t pid = (pid_t)atoi(de->d_name);
		if (pid == self) continue;

		char fddir[64];
		snprintf(fddir, sizeof(fddir), "/proc/%d/fd", pid);
		DIR *fds = opendir(fddir);
		if (!fds) continue;   /* gone, or not ours to look at */

		struct dirent *fe;
		while ((fe = readdir(fds))) {
			if (fe->d_name[0] == '.') continue;
			char link[64 + NAME_MAX + 2], buf[PATH_MAX];
			snprintf(link, sizeof(link), "%s/%s", fddir, fe->d_name);
			ssize_t n = readlink(link, buf, sizeof(buf) - 1);
			if (n < 0) continue;
			buf[n] = '\0';
			if (strcmp(buf, node) == 0 || strcmp(buf, sink_path) == 0) {
				found = 1;
				break;
			}
		}
		closedir(fds);
	}
	closedir(proc);
	return found;
}

static int v4l2_open_sink(const char *path, int w, int h, size_t frame_sz)
{
	struct stat st;
	if (stat(path, &st) < 0) { perror(path); return -1; }
	if (!S_ISCHR(st.st_mode)) {
		fprintf(stderr, "%s is not a character device\n", path);
		return -1;
	}

	int fd = open(path, O_RDWR);
	if (fd < 0) { perror(path); return -1; }

	struct v4l2_capability cap;
	memset(&cap, 0, sizeof(cap));
	if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0)
		printf("sink: %s (%s)\n", cap.card, cap.driver);

	struct v4l2_format f;
	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	f.fmt.pix.width        = w;
	f.fmt.pix.height       = h;
	f.fmt.pix.pixelformat  = g_fourcc;
	f.fmt.pix.field        = V4L2_FIELD_NONE;
	f.fmt.pix.bytesperline = (g_fourcc == V4L2_PIX_FMT_YUYV) ? w * 2 : w;
	f.fmt.pix.sizeimage    = frame_sz;
	f.fmt.pix.colorspace   = V4L2_COLORSPACE_SRGB;
	if (ioctl(fd, VIDIOC_S_FMT, &f) < 0) {
		perror("VIDIOC_S_FMT");
		close(fd);
		return -1;
	}
	/*
	 * S_FMT returning 0 does not mean the driver took what we asked for -
	 * V4L2 lets it substitute a format it does support. Read back what it
	 * actually stored. (v4l2loopback has no NV21, and silently answering
	 * with BGR4 is exactly how this went wrong once.)
	 */
	if (f.fmt.pix.pixelformat != (uint32_t)g_fourcc ||
	    f.fmt.pix.width != (uint32_t)w || f.fmt.pix.height != (uint32_t)h) {
		fprintf(stderr, "sink rejected %s %dx%d, gave %.4s %ux%u\n",
			g_fourcc_name, w, h, (char *)&f.fmt.pix.pixelformat,
			f.fmt.pix.width, f.fmt.pix.height);
		close(fd);
		return -1;
	}
	printf("sink format: %dx%d %s, sizeimage=%u\n", w, h, g_fourcc_name,
	       f.fmt.pix.sizeimage);
	return fd;
}

/*
 * ---- image settings ----
 *
 * One set for every sensor, plus after --sensor NAME a set for that sensor
 * alone. A setting comes from the set of the sensor the bridge opens if given
 * there, else from the common set, else from that sensor's default, else it
 * is off: the tuning's own. CamX reports no sensor name, so the width of the
 * pixel array tells the sensors apart.
 *
 * Values are checked when they come into use: the common set before anything
 * is opened, a sensor's set once it is the one fitted. A bad value for the
 * other sensor is only reported, so it cannot keep this one from starting.
 */
enum {
	IMG_SHARPNESS, IMG_MAX_EXPOSURE,
	IMG_SATURATION, IMG_CONTRAST, IMG_LTM,
	IMG_LOWLIGHT_SHARPNESS, IMG_LOWLIGHT_LTM,
	IMG_N
};
static const struct {
	const char *opt;                   /* --opt */
	double lo, hi;                     /* valid range */
	int integer;
	double off;                        /* leaves the tuning alone */
} g_img[IMG_N] = {
	[IMG_SHARPNESS]          = { "sharpness",            -1,    6, 1, -1 },
	[IMG_MAX_EXPOSURE]       = { "max-exposure",          0, 1000, 0,  0 },
	[IMG_SATURATION]         = { "saturation",           -1,   10, 1, -1 },
	[IMG_CONTRAST]           = { "contrast",             -1,   10, 1, -1 },
	[IMG_LTM]                = { "ltm-contrast",       -100,  100, 0,  0 },
	[IMG_LOWLIGHT_SHARPNESS] = { "lowlight-sharpness",   -1,    6, 1, -1 },
	[IMG_LOWLIGHT_LTM]       = { "lowlight-ltm",       -100,  100, 0, TONE_UNSET },
};
#define OPT_IMG 0x100                  /* getopt value of g_img[k]: OPT_IMG + k */

enum { SENSOR_IMX219, SENSOR_IMX519, NSENSORS };
static const struct { const char *name; int width; } g_sensors[NSENSORS] = {
	[SENSOR_IMX219] = { "imx219", 3280 },
	[SENSOR_IMX519] = { "imx519", 4656 },
};
#define TAG_PIXEL_ARRAY_SIZE 0x000f0006u   /* int32 width, height */

/*
 * Each sensor's defaults; NULL keeps the tuning's own. Without them the
 * IMX219 comes out soft, grey and flat. Its exposure cap needs the mains
 * frequency, so with --antibanding auto it is left off. usage() prints
 * this table.
 */
static const char *const g_sensor_defaults[NSENSORS][IMG_N] = {
	[SENSOR_IMX219] = {
		[IMG_SHARPNESS] = "6", [IMG_MAX_EXPOSURE] = "30",
		[IMG_SATURATION] = "6", [IMG_CONTRAST] = "6", [IMG_LTM] = "30",
		[IMG_LOWLIGHT_SHARPNESS] = "2", [IMG_LOWLIGHT_LTM] = "0",
	},
};

/* Where a setting in force came from. */
enum { FROM_SENSOR, FROM_COMMON, FROM_DEFAULT };
static const char *const g_from[] = { "own", "common", "default" };

/* Parse s as setting k: 0 and *v, or -1 if it is not a number in range. */
static int img_parse(int k, const char *s, double *v)
{
	char *end;
	double x = strtod(s, &end);
	if (end == s || *end || !(x >= g_img[k].lo && x <= g_img[k].hi) ||
	    (g_img[k].integer && x != (double)(long)x))
		return -1;
	*v = x;
	return 0;
}

/* Setting k for sensor s (-1: not recognised): the value as given, or NULL
 * for off; *from says where it came from. val[0] is the common set and
 * val[1 + i] that of g_sensors[i]. */
static const char *img_pick(const char *(*val)[IMG_N], int s, int k, int *from)
{
	if (s >= 0 && val[1 + s][k]) { *from = FROM_SENSOR; return val[1 + s][k]; }
	if (val[0][k])               { *from = FROM_COMMON; return val[0][k]; }
	if (s >= 0 && g_sensor_defaults[s][k]) {
		*from = FROM_DEFAULT;
		return g_sensor_defaults[s][k];
	}
	return NULL;
}

/* Put setting k into the request. The "sensor:" line has already listed it as
 * in force, so a request without room for the tag gets a line saying it is
 * not applied after all. */
static void img_put(void *settings, int k, uint32_t tag, int type, double v)
{
	if (meta_put(settings, tag, type, v) != 0)
		fprintf(stderr, "--%s %g not applied: no room in the request for its tag\n",
		        g_img[k].opt, v);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
"usage: %s --v4l2-output PATH [--camera N] [--size WxH]\n"
"\n"
"  --v4l2-output PATH   v4l2loopback node to write to, e.g. /dev/tachyon-camera\n"
"  --camera N           HAL camera id (CSI1 is 0, CSI2 is 1). default 0\n"
"  --size WxH           capture size, must be one the HAL advertises. default 1280x960\n"
"  --format FMT         nv12 (default) or yuyv. yuyv costs an extra conversion\n"
"                       but is what desktop camera apps expect from a webcam\n"
"  --antibanding MODE   50, 60 or auto: mains frequency AE keeps exposures\n"
"                       in step with. default auto\n"
"  --sensor NAME        imx219 or imx519: the image options after it are for\n"
"                       that sensor only, over those before it\n"
"\n"
"Image options, each also per sensor (see --sensor):\n"
"  --sharpness N        ISP sharpening 0..6; -1 is the tuning's own\n"
"  --max-exposure MS    prefer exposure time over gain, up to MS milliseconds\n"
"                       (less noise, more motion blur). Needs --antibanding\n"
"                       50 or 60 to keep exposures in step with the lights.\n"
"                       0 leaves exposure to AE\n"
"  --saturation N       0..10 (tuning default 5); -1 is the tuning's own\n"
"  --contrast N         contrast level 1..10; -1 is the tuning's own (so is 0,\n"
"                       which CamX ignores)\n"
"  --ltm-contrast N     local tone-map dynamic contrast, -100..100; 0 is the\n"
"                       tuning's own\n"
"  --lowlight-sharpness N  sharpness to ramp down to as ISO climbs from 250\n"
"                       to 800 (dim light); ignored while sharpness is -1.\n"
"                       -1 keeps the sharpness at every light level\n"
"  --lowlight-ltm N     the same for --ltm-contrast; no ramp while unset or\n"
"                       equal to --ltm-contrast (-1 is a value like any other)\n"
"\n"
"Unset, an image option takes the sensor's default, else the tuning's own:\n",
		argv0);
	for (int i = 0; i < NSENSORS; i++) {
		int col = fprintf(stderr, "  %-7s", g_sensors[i].name), n = 0;
		for (int k = 0; k < IMG_N; k++) {
			const char *d = g_sensor_defaults[i][k];
			if (!d)
				continue;
			int len = (int)(strlen(g_img[k].opt) + 1 + strlen(d));
			if (n && col + 2 + len > 78) {
				fprintf(stderr, ",\n%9s", "");
				col = 9;
			} else if (n) {
				col += fprintf(stderr, ", ");
			}
			col += fprintf(stderr, "%s %s", g_img[k].opt, d);
			n++;
		}
		fprintf(stderr, "%s\n", n ? "" : "the tuning's own");
	}
	fprintf(stderr,
"The max-exposure default needs --antibanding 50 or 60. Under auto the imx219\n"
"runs short exposures at high gain (noisier, softer). Set the mains frequency.\n"
"\n"
"Holds the HAL3 camera open for as long as it runs; native clients such as\n"
"camx-capture cannot use that camera meanwhile. Stops cleanly on SIGTERM.\n");
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	const char *sink_path = NULL;
	int cam_index = 0, W = 1280, H = 960;
	int antibanding = AE_ANTIBANDING_AUTO;
	/* image options as given: [0] every sensor, [1 + i] g_sensors[i] */
	const char *img_val[1 + NSENSORS][IMG_N] = { { 0 } };
	int img_to = 0;                    /* the set the next one goes to */

	static const struct option base_opts[] = {
		{ "v4l2-output", required_argument, 0, 'o' },
		{ "camera",      required_argument, 0, 'c' },
		{ "size",        required_argument, 0, 's' },
		{ "format",      required_argument, 0, 'f' },
		{ "antibanding", required_argument, 0, 'a' },
		{ "sensor",      required_argument, 0, 'N' },
		{ "help",        no_argument,       0, 'h' },
	};
	enum { NBASE = sizeof(base_opts) / sizeof(base_opts[0]) };
	struct option opts[NBASE + IMG_N + 1];
	memcpy(opts, base_opts, sizeof(base_opts));
	for (int k = 0; k < IMG_N; k++)
		opts[NBASE + k] = (struct option){ g_img[k].opt, required_argument, 0, OPT_IMG + k };
	opts[NBASE + IMG_N] = (struct option){ 0, 0, 0, 0 };
	int c;
	while ((c = getopt_long(argc, argv, "o:c:s:f:a:N:h", opts, NULL)) != -1) {
		switch (c) {
		case 'o': sink_path = optarg; break;
		case 'c':
			cam_index = atoi(optarg);
			if (cam_index < 0) { fprintf(stderr, "bad --camera\n"); return 2; }
			break;
		case 's':
			if (sscanf(optarg, "%dx%d", &W, &H) != 2 || W <= 0 || H <= 0) {
				fprintf(stderr, "bad --size, want WxH\n"); return 2;
			}
			break;
		case 'f':
			if (!strcmp(optarg, "nv12")) {
				g_fourcc = V4L2_PIX_FMT_NV12;
				g_fourcc_name = "NV12";
			} else if (!strcmp(optarg, "yuyv") || !strcmp(optarg, "yuy2")) {
				g_fourcc = V4L2_PIX_FMT_YUYV;
				g_fourcc_name = "YUYV";
			} else {
				fprintf(stderr, "bad --format, want nv12 or yuyv\n");
				return 2;
			}
			break;
		case 'a':
			if (!strcmp(optarg, "50"))        antibanding = AE_ANTIBANDING_50HZ;
			else if (!strcmp(optarg, "60"))   antibanding = AE_ANTIBANDING_60HZ;
			else if (!strcmp(optarg, "auto")) antibanding = AE_ANTIBANDING_AUTO;
			else { fprintf(stderr, "bad --antibanding, want 50, 60 or auto\n"); return 2; }
			break;
		case 'N': {
			int i = 0;
			while (i < NSENSORS && strcmp(optarg, g_sensors[i].name))
				i++;
			if (i == NSENSORS) { fprintf(stderr, "bad --sensor, want imx219 or imx519\n"); return 2; }
			img_to = 1 + i;
			break;
		}
		case 'h': usage(argv[0]); return 0;
		default:
			if (c >= OPT_IMG && c < OPT_IMG + IMG_N) {
				img_val[img_to][c - OPT_IMG] = optarg;
				break;
			}
			usage(argv[0]);
			return 2;
		}
	}
	if (!sink_path) { usage(argv[0]); return 2; }
	/* The common set applies whatever the sensor: check it now. */
	for (int k = 0; k < IMG_N; k++) {
		double v;
		if (img_val[0][k] && img_parse(k, img_val[0][k], &v) != 0) {
			fprintf(stderr, "bad --%s '%s', want %g..%g\n",
			        g_img[k].opt, img_val[0][k], g_img[k].lo, g_img[k].hi);
			return 2;
		}
	}

	/*
	 * Install handlers before anything is acquired. SA_RESTART is left off
	 * so a signal breaks the blocking wait in the frame loop instead of
	 * being swallowed until the next result arrives.
	 */
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT,  &sa, NULL);
	signal(SIGPIPE, SIG_IGN);   /* consumer closing the node must not kill us */

	/*
	 * Everything acquired below is released through the single `out:` path,
	 * so any failure still tears the HAL down properly - a half-closed CamX
	 * session makes the *next* open() fail, which under systemd turns one
	 * bad start into a restart loop.
	 */
	int rc_exit = 1;
	void *lib = NULL;
	struct hw_device *dev = NULL;
	struct camera3_device *cam = NULL;
	int v4l2_fd = -1;
	uint8_t *stage = NULL;
	void *settings = NULL;
	int heap_fd_open = 0;
	size_t slot_sz = 0;

	lib = dlopen(HAL_PATH, RTLD_NOW);
	if (!lib) { fprintf(stderr, "dlopen: %s\n", dlerror()); goto out; }
	struct camera_module *mod = dlsym(lib, "HMI");
	if (!mod || mod->common.tag != HARDWARE_MODULE_TAG) {
		fprintf(stderr, "bad HMI\n"); goto out;
	}
	int ncam = mod->get_number_of_cameras();
	if (ncam <= 0) { fprintf(stderr, "no cameras\n"); rc_exit = EXIT_NO_CAMERA; goto out; }
	if (cam_index >= ncam) {
		fprintf(stderr, "--camera %d but only %d present"
			" (is the matching overlay enabled?)\n", cam_index, ncam);
		rc_exit = EXIT_NO_CAMERA;
		goto out;
	}
	printf("cameras: %d, using %d\n", ncam, cam_index);

	/* Which sensor this is decides the image settings. */
	int si = -1;
	double px = 0;
	struct camera_info info;
	if (mod->get_camera_info(cam_index, &info) == 0 && info.static_camera_characteristics)
		meta_get(info.static_camera_characteristics, TAG_PIXEL_ARRAY_SIZE, &px);
	for (int i = 0; i < NSENSORS; i++)
		if ((int)px == g_sensors[i].width)
			si = i;
	const char *sensor = si >= 0 ? g_sensors[si].name : "unknown";

	/* The settings in force, see "image settings" above; off is the tuning's own. */
	double img[IMG_N];
	const char *img_s[IMG_N];          /* as given, NULL when off */
	int img_from[IMG_N] = { 0 };
	for (int k = 0; k < IMG_N; k++) {
		img[k] = g_img[k].off;
		img_s[k] = img_pick(img_val, si, k, &img_from[k]);
		if (!img_s[k])
			continue;
		if (img_parse(k, img_s[k], &img[k]) != 0) {
			fprintf(stderr, "bad --%s '%s' for %s, want %g..%g\n",
			        g_img[k].opt, img_s[k], sensor, g_img[k].lo, g_img[k].hi);
			rc_exit = 2;
			goto out;
		}
		/* Steps of whole mains periods need the mains frequency: with
		 * --antibanding auto the exposure stays AE's. */
		if (k == IMG_MAX_EXPOSURE && img[k] > 0 && antibanding == AE_ANTIBANDING_AUTO) {
			printf("%s: --max-exposure %s (%s) not used: needs --antibanding 50 or 60\n",
			       sensor, img_s[k], g_from[img_from[k]]);
			img[k] = g_img[k].off;
			img_s[k] = NULL;
		}
	}
	/* Sharpness -1 hands sharpening back to the tuning, and its low-light
	 * ramp with it: the ramp has no number to start from. A default is
	 * dropped quietly; only a value someone set gets a note. */
	if (img[IMG_LOWLIGHT_SHARPNESS] >= 0 && img[IMG_SHARPNESS] < 0) {
		if (img_from[IMG_LOWLIGHT_SHARPNESS] != FROM_DEFAULT)
			fprintf(stderr, "--lowlight-sharpness %s ignored: sharpness is the tuning's own\n",
			        img_s[IMG_LOWLIGHT_SHARPNESS]);
		img[IMG_LOWLIGHT_SHARPNESS] = -1;
		img_s[IMG_LOWLIGHT_SHARPNESS] = NULL;
	}
	/* Another sensor's set does not apply here: a mistake in it is only reported. */
	for (int i = 0; i < NSENSORS; i++) {
		for (int k = 0; i != si && k < IMG_N; k++) {
			double v;
			if (img_val[1 + i][k] && img_parse(k, img_val[1 + i][k], &v) != 0)
				fprintf(stderr, "note: bad --%s '%s' for %s, unused: this is %s\n",
				        g_img[k].opt, img_val[1 + i][k], g_sensors[i].name, sensor);
		}
	}
	char used[512] = "";
	size_t un = 0;
	for (int k = 0; k < IMG_N; k++)
		if (img_s[k] && un < sizeof(used))
			un += snprintf(used + un, sizeof(used) - un, " %s %.12s (%s)",
			               g_img[k].opt, img_s[k], g_from[img_from[k]]);
	printf("sensor: %s (pixel array %.0f wide), image settings:%s\n",
	       sensor, px, un ? used : " the tuning's own");

	char cam_id[16];
	snprintf(cam_id, sizeof(cam_id), "%d", cam_index);

	struct hw_module_methods *mm = mod->common.methods;
	int rc = mm->open(&mod->common, cam_id, &dev);
	if (rc || !dev) { fprintf(stderr, "open failed rc=%d\n", rc); dev = NULL; goto out; }
	cam = (struct camera3_device *)dev;

	static struct camera3_callback_ops cbs = { on_result, on_notify, NULL, NULL };
	g_af_debug = getenv("TACHYON_AF_DEBUG") != NULL;
	g_result_meta_hook = result_hook;
	rc = cam->ops->initialize(dev, &cbs);
	if (rc) { fprintf(stderr, "initialize rc=%d\n", rc); goto out; }

	struct camera3_stream st;
	memset(&st, 0, sizeof(st));
	st.stream_type = 0;                  /* OUTPUT */
	st.width = W; st.height = H;
	st.format = 0x23;                    /* HAL_PIXEL_FORMAT_YCbCr_420_888 */
	st.usage = 0x00000003;
	st.data_space = 0;
	st.rotation = 0;
	struct camera3_stream *streams[1] = { &st };
	struct camera3_stream_configuration cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.num_streams = 1;
	cfg.streams = streams;
	cfg.operation_mode = 0;
	rc = cam->ops->configure_streams(dev, &cfg);
	if (rc) {
		fprintf(stderr, "configure_streams rc=%d - is %dx%d advertised?\n", rc, W, H);
		goto out;
	}

	/*
	 * Plane geometry the IPE actually writes: luma and chroma are each
	 * scanline-aligned, so the buffer is ystride * (yscan + cscan) - not
	 * ystride * yscan * 3/2. This is the layout camx-capture uses.
	 */
	/* 64, not 128: CamX's own row alignment - see camx-capture.c. */
	const size_t ystride = ALIGN_UP((size_t)W, 64);
	const size_t yscan   = ALIGN_UP((size_t)H, 64);
	const size_t cscan   = ALIGN_UP(((size_t)H + 1) / 2, 64);
	slot_sz = ystride * (yscan + cscan);
	const size_t packed_sz = (g_fourcc == V4L2_PIX_FMT_YUYV)
				 ? (size_t)W * H * 2      /* 4:2:2 packed */
				 : (size_t)W * H * 3 / 2; /* 4:2:0 semi-planar */

	for (int k = 0; k < NBUF; k++) {
		g_slots[k].fd = dma_alloc(slot_sz);
		if (g_slots[k].fd < 0) goto out;
		heap_fd_open = k + 1;
		g_slots[k].size = slot_sz;
		struct slot *s = &g_slots[k];
		/* Must match what the HAL expects field for field - a wrong
		 * numFds/numInts or a missing buffer_type comes back as
		 * NOTIFY ERROR code 4 (BUFFER) on every frame. */
		s->ph.version = (int)sizeof(struct native_handle);
		s->ph.numFds  = 2;
		s->ph.numInts = (int)((sizeof(struct priv_handle) - sizeof(struct native_handle))
				      / sizeof(int)) - 2;
		s->ph.fd = s->fd; s->ph.fd_metadata = -1;
		s->ph.magic = PRIV_MAGIC;
		s->ph.width = (int)ystride; s->ph.height = (int)yscan;
		s->ph.unaligned_width = W; s->ph.unaligned_height = H;
		s->ph.format = 0x23; s->ph.buffer_type = 1;
		s->ph.layer_count = 1;
		s->ph.usage = st.usage;
		s->ph.size = (unsigned)slot_sz;
		s->ph.id = (uint64_t)k;
		s->handle = &s->ph;
		s->sb.stream = &st;
		s->sb.buffer = &s->handle;
		s->sb.status = 0;
		s->sb.acquire_fence = -1;
		s->sb.release_fence = -1;
	}

	const void *ro = cam->ops->construct_default_request_settings(dev, 1 /* PREVIEW */);
	if (!ro) { fprintf(stderr, "no default settings\n"); goto out; }
	const struct cam_meta *rom = ro;
	settings = malloc(rom->size);
	if (!settings) { perror("malloc settings"); goto out; }
	memcpy(settings, ro, rom->size);
	meta_set(settings, TAG_AE_ANTIBANDING, antibanding);
	if (img[IMG_SHARPNESS] >= 0)
		meta_set(settings, TAG_SHARPNESS_STRENGTH, img[IMG_SHARPNESS]);
	if (img[IMG_SATURATION] >= 0)
		img_put(settings, IMG_SATURATION, TAG_SATURATION, 1, img[IMG_SATURATION]);
	if (img[IMG_CONTRAST] >= 1)          /* CamX ignores 0: the tuning's own */
		img_put(settings, IMG_CONTRAST, TAG_CONTRAST_LEVEL, 1, img[IMG_CONTRAST]);
	if (img[IMG_LTM] != 0)
		img_put(settings, IMG_LTM, TAG_LTM_DYN_CONTRAST, 2, img[IMG_LTM]);
	if (img[IMG_MAX_EXPOSURE] > 0)       /* only with 50 or 60, see above */
		expo_init(settings, img[IMG_MAX_EXPOSURE],     /* says why if it cannot */
		          antibanding == AE_ANTIBANDING_50HZ ? 10.0 : 1000.0 / 120,
		          1000.0 / 30 /* CamX's default rate; not pinned here */);
	tone_init(settings, (int)img[IMG_SHARPNESS], (int)img[IMG_LOWLIGHT_SHARPNESS],
	          img[IMG_LTM], img[IMG_LOWLIGHT_LTM]);

	uint32_t next_frame = 0;
	for (int k = 0; k < NBUF; k++) {
		struct camera3_capture_request req;
		memset(&req, 0, sizeof(req));
		req.frame_number = next_frame++;
		req.settings = settings;
		req.num_output_buffers = 1;
		req.output_buffers = &g_slots[k].sb;
		rc = cam->ops->process_capture_request(dev, &req);
		if (rc) { fprintf(stderr, "initial request rc=%d\n", rc); goto out; }
	}

	/*
	 * Sink and CPU mappings come up only after the requests are queued.
	 * Doing either of them earlier is what stops the pipeline from ever
	 * producing a frame; camx-capture has always used this order.
	 */
	v4l2_fd = v4l2_open_sink(sink_path, W, H, packed_sz);
	if (v4l2_fd < 0) goto out;

	stage = malloc(packed_sz);
	if (!stage) { perror("malloc"); goto out; }

	for (int k = 0; k < NBUF; k++) {
		g_slots[k].map = mmap(NULL, slot_sz, PROT_READ, MAP_SHARED,
				      g_slots[k].fd, 0);
		if (g_slots[k].map == MAP_FAILED) {
			perror("mmap");
			g_slots[k].map = NULL;
			goto out;
		}
	}

	printf("streaming %dx%d %s -> %s\n", W, H, g_fourcc_name, sink_path);

	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	unsigned long pushed = 0, dropped = 0;
	int consecutive_timeouts = 0;

	/* Idle throttling state; see the notes above sink_has_consumer(). */
	struct timespec last_check = t0, last_seen = t0;
	int idle = 0;

	while (!g_stop) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 5;

		int k = -1, kstat = 0, kfence = -1;
		pthread_mutex_lock(&g_lock);
		while (g_nready == 0 && !g_stop) {
			if (pthread_cond_timedwait(&g_cond, &g_lock, &ts) != 0) break;
		}
		for (int i = 0; i < NBUF; i++) {
			if (g_ready[i]) {
				k = i;
				kstat = g_ready_status[i]; kfence = g_ready_fence[i];
				g_ready[i] = 0; g_nready--; break;
			}
		}
		pthread_mutex_unlock(&g_lock);

		if (g_stop) break;
		if (k < 0) {
			/*
			 * Bounded, not infinite: if the pipeline stops delivering
			 * we exit non-zero and let systemd's rate limit stop the
			 * restarts, rather than spinning here forever.
			 */
			if (++consecutive_timeouts >= 3) {
				fprintf(stderr, "no frames for %ds, giving up\n", 5 * 3);
				goto out;
			}
			continue;
		}
		consecutive_timeouts = 0;

		consume_release_fence(kfence);

		if (kstat == 0) {
			struct dma_buf_sync sy = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
			ioctl(g_slots[k].fd, DMA_BUF_IOCTL_SYNC, &sy);
			const uint8_t *src = g_slots[k].map;
			if (g_fourcc == V4L2_PIX_FMT_YUYV) {
				/*
				 * NV21 (4:2:0 semi-planar, V first) -> YUYV
				 * (4:2:2 packed). Chroma is duplicated down the
				 * pair of luma rows that share it. Costs more
				 * than the NV12 path - a full interleave plus
				 * 33% more output - but YUYV is what UVC webcams
				 * present, so desktop apps are actually tested
				 * against it.
				 */
				for (int r = 0; r < H; r++) {
					const uint8_t *sy = src + (size_t)r * ystride;
					const uint8_t *sc = src + (size_t)(yscan + r / 2) * ystride;
					uint8_t *d = stage + (size_t)r * W * 2;
					for (int cc = 0; cc + 1 < W; cc += 2) {
						d[cc * 2 + 0] = sy[cc];
						d[cc * 2 + 1] = sc[cc + 1];  /* U */
						d[cc * 2 + 2] = sy[cc + 1];
						d[cc * 2 + 3] = sc[cc];      /* V */
					}
				}
			} else {
				for (int r = 0; r < H; r++)
					memcpy(stage + (size_t)r * W,
					       src + (size_t)r * ystride, W);
				/*
				 * The IPE emits NV21 (V first) but v4l2loopback
				 * only advertises NV12, so swap each chroma byte
				 * pair while de-striding rather than paying for a
				 * second pass.
				 */
				uint8_t *cdst = stage + (size_t)W * H;
				for (int r = 0; r < (H + 1) / 2; r++) {
					const uint8_t *s = src + (size_t)(yscan + r) * ystride;
					uint8_t *d = cdst + (size_t)r * W;
					for (int cc = 0; cc + 1 < W; cc += 2) {
						d[cc]     = s[cc + 1];   /* U */
						d[cc + 1] = s[cc];       /* V */
					}
				}
			}
			sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
			ioctl(g_slots[k].fd, DMA_BUF_IOCTL_SYNC, &sy);

			size_t off = 0;
			while (off < packed_sz) {
				ssize_t n = write(v4l2_fd, stage + off, packed_sz - off);
				if (n < 0 && errno == EINTR) continue;   /* signal, retry */
				if (n <= 0) break;
				off += (size_t)n;
			}
			if (off == packed_sz) pushed++; else dropped++;
		} else {
			dropped++;
		}

		if (((pushed + dropped) % 300) == 0) {
			struct timespec t1;
			clock_gettime(CLOCK_MONOTONIC, &t1);
			double el = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
			/* One line: journald rate-limits the bridge and drops the
			 * start-up lines first. */
			char extra[160] = "";
			int x = 0;
			struct result_info res = result_get();
			if (g_expo.enabled && res.have)
				x += snprintf(extra + x, sizeof(extra) - x, ", exposure %.1f ms ISO %.0f",
				              g_expo.cur_ms, res.iso);
			if (g_tone.enabled)
				x += snprintf(extra + x, sizeof(extra) - x, ", sharpness %.0f LTM %.0f",
				              g_tone.sharp_cur, g_tone.ltm_cur);
			struct awb_info awb = awb_get();
			if (awb.have)
				x += snprintf(extra + x, sizeof(extra) - x, ", AWB %.0fK R %.2f B %.2f",
				              awb.cct, awb.r, awb.b);
			printf("%lu pushed, %lu dropped, %.1f fps%s\n",
			       pushed, dropped, el > 0 ? pushed / el : 0.0, extra);
		}

		/*
		 * Decide whether anyone is watching, once a second. Checking per
		 * frame would put a /proc walk on the hot path for no benefit -
		 * a consumer appearing half a second late costs nothing, since
		 * the pipeline is already warm and the next full-rate frame is
		 * 33 ms away.
		 */
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec != last_check.tv_sec) {
			last_check = now;
			if (sink_has_consumer(sink_path)) {
				last_seen = now;
				if (idle) {
					idle = 0;
					meta_set(settings, TAG_AF_MODE, AF_MODE_CONTINUOUS);
					expo_resume(next_frame);
					tone_resume(next_frame);
					printf("consumer attached, full rate, AF resumed\n");
					fflush(stdout);
				}
			} else if (!idle && now.tv_sec - last_seen.tv_sec >= IDLE_AFTER_SEC &&
			           now.tv_sec - t0.tv_sec >= FULL_RATE_AFTER_START_SEC) {
				idle = 1;
				meta_set(settings, TAG_AF_MODE, AF_MODE_AUTO);
				printf("no consumer, throttling to %d fps, AF parked\n", IDLE_FPS);
				fflush(stdout);
			}
		}

		/*
		 * Throttle by delaying the resubmit rather than by dropping
		 * frames. CamX only works when a request is outstanding, so
		 * spacing the requests out is what actually saves the power;
		 * skipping our own conversion would leave the HAL running flat
		 * out for nobody.
		 */
		if (idle) {
			struct timespec nap = { .tv_sec = 0,
			                        .tv_nsec = 1000000000L / IDLE_FPS };
			nanosleep(&nap, NULL);
			if (g_stop) break;
		}

		/*
		 * Idle frames steer nothing: nobody sees them, and at the idle
		 * rate the gain does not follow the exposure (the loop hunted
		 * 20 <-> 30 ms every 4 s). When a consumer attaches, steering
		 * waits for frames requested at full rate (expo_resume()).
		 */
		if (!idle) {
			expo_step(settings, next_frame);
			tone_step(settings, next_frame);
		}

		/* Hand the buffer back so the pipeline never runs dry. */
		struct camera3_capture_request req;
		memset(&req, 0, sizeof(req));
		req.frame_number = next_frame++;
		req.settings = settings;
		req.num_output_buffers = 1;
		req.output_buffers = &g_slots[k].sb;
		rc = cam->ops->process_capture_request(dev, &req);
		if (rc) { fprintf(stderr, "resubmit rc=%d\n", rc); goto out; }
	}

	printf("stopping: %lu pushed, %lu dropped\n", pushed, dropped);
	rc_exit = 0;

out:
	/*
	 * One teardown path for every exit. Closing the HAL device first stops
	 * the pipeline before its buffers go away; doing it the other way round
	 * leaves the kernel signalling sync objects that no longer exist.
	 */
	if (dev && dev->close)
		dev->close(dev);
	for (int k = 0; k < heap_fd_open; k++) {
		if (g_slots[k].map)
			munmap(g_slots[k].map, g_slots[k].size);
		if (g_slots[k].fd >= 0)
			close(g_slots[k].fd);
	}
	if (v4l2_fd >= 0) close(v4l2_fd);
	free(stage);
	free(settings);
	if (lib) dlclose(lib);
	return rc_exit;
}
