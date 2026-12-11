// SPDX-License-Identifier: MIT
/*
 * hermes-kms-gpu-pair: let a compositor drive a Hermes-KMS output from a real
 * GPU without a CPU copy.
 *
 * A Hermes-KMS card is a platform device with no GPU of its own. Compositors
 * that pair each KMS device with a render device (KWin 6.x's GpuManager) only
 * pair platform devices with platform render devices, so a Hermes-KMS card
 * never pairs with a PCI GPU. The output then falls back to a per-frame CPU
 * copy into an 8-bit dumb buffer, which also loses HDR's 10 bits.
 *
 * Preloaded into the compositor (LD_PRELOAD), this library answers two public
 * C calls for Hermes-KMS cards only:
 *
 *  - drmGetDevices2(): when called from the compositor itself (not from Mesa
 *    or libdrm), a Hermes-KMS card is reported on the GPU's PCI bus, so the
 *    compositor pairs it with that GPU's render device.
 *  - gbm_create_device(fd): for a Hermes-KMS card's fd, a GBM device on the
 *    GPU's render node is returned, so the card's buffers are allocated on
 *    the GPU in a layout the card accepts (its plane's modifiers), rendered
 *    there and handed to the card by dma-buf (PRIME), the way gamescope does.
 *    gbm_device_get_fd() still returns the card's fd for that device to the
 *    compositor, so its dumb buffers (cursors, software paths) keep being
 *    created on the card.
 *
 * Nothing else changes: other devices and other callers see libdrm and GBM
 * unchanged, and the compositor's own test commit still rejects a buffer the
 * card can't scan out.
 *
 * Environment:
 *  HERMES_KMS_PAIR_GPU=/dev/dri/renderD128  GPU render node (default: the
 *                                           first PCI render node that is not
 *                                           a Hermes-KMS device)
 *  HERMES_KMS_PAIR_CALLER=libkwin           rewrite drmGetDevices2 only for
 *                                           callers whose object path contains
 *                                           this (default "libkwin"; "*" = any)
 *  HERMES_KMS_PAIR_DEBUG=1                  log decisions to stderr
 *  HERMES_KMS_PAIR_SYSFS=/sys               sysfs root (tests only)
 *  HERMES_KMS_PAIR_DEVDIR=/dev/dri          DRM device directory (tests only)
 *  HERMES_KMS_PAIR_TRACE=1                  when an atomic commit on a Hermes-KMS
 *                                           card fails, print its plane, CRTC and
 *                                           connector properties (first 5 failures)
 *
 * Once loaded, the library removes itself from LD_PRELOAD, so the programs
 * the compositor starts (Xwayland, apps, games) don't load it.
 *
 * libdrm also folds every Hermes-KMS card into one entry: it tells platform
 * devices apart by MODALIAS, which is "platform:hermes-kms" for all of them
 * (drmFoldDuplicatedDevices). For the compositor, the drmGetDevices2() hook
 * adds back each Hermes-KMS card that folding removed, so every card can be
 * paired. (The driver-side fix is a unique bus identity per card.)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <inttypes.h>

#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define HKP_MAX_REDIRECTS 16

static pthread_mutex_t hkp_lock = PTHREAD_MUTEX_INITIALIZER;

struct hkp_redirect {
	struct gbm_device *gbm;
	int card_fd;    /* the compositor's fd for the Hermes-KMS card */
	int render_fd;  /* our fd for the GPU render node backing it */
};
static struct hkp_redirect hkp_redirects[HKP_MAX_REDIRECTS];

/*
 * Copy LD_PRELOAD value `in` to `out` without the entries naming this library
 * (any directory). Entries are separated by spaces or colons, as ld.so reads
 * them; the result is space separated. Returns true if an entry was removed.
 */
bool hermes_kms_gpu_pair_strip_preload(const char *in, char *out, size_t size)
{
	static const char self[] = "libhermes-kms-gpu-pair.so";
	size_t used = 0;
	bool removed = false;

	if (!size)
		return false;
	out[0] = '\0';
	while (in && *in) {
		size_t len = strcspn(in, " :");
		const char *slash = memrchr(in, '/', len);
		const char *base = slash ? slash + 1 : in;
		size_t base_len = len - (size_t)(base - in);

		if (len && base_len == sizeof(self) - 1 && !memcmp(base, self, base_len)) {
			removed = true;
		} else if (len && used + !!used + len < size) {
			if (used)
				out[used++] = ' ';
			memcpy(out + used, in, len);
			used += len;
			out[used] = '\0';
		}
		in += len;
		in += strspn(in, " :");
	}
	return removed;
}

__attribute__((constructor)) static void hkp_leave_preload(void)
{
	const char *v = getenv("LD_PRELOAD");
	char *rest;

	if (!v)
		return;
	rest = malloc(strlen(v) + 1);
	if (!rest)
		return;
	if (hermes_kms_gpu_pair_strip_preload(v, rest, strlen(v) + 1)) {
		if (*rest)
			setenv("LD_PRELOAD", rest, 1);
		else
			unsetenv("LD_PRELOAD");
	}
	free(rest);
}

static bool hkp_debug(void)
{
	const char *v = getenv("HERMES_KMS_PAIR_DEBUG");
	return v && *v && strcmp(v, "0") != 0;
}

static void hkp_log(const char *fmt, ...)
{
	va_list ap;

	if (!hkp_debug())
		return;
	va_start(ap, fmt);
	fputs("hermes-kms-gpu-pair: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static const char *hkp_sysfs(void)
{
	const char *root = getenv("HERMES_KMS_PAIR_SYSFS");
	return root && *root ? root : "/sys";
}

/* Is the DRM node with this device number a Hermes-KMS device? */
static bool hkp_is_hermes_rdev(dev_t rdev)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/dev/char/%u:%u/device/hermes_kms_role",
		 hkp_sysfs(), major(rdev), minor(rdev));
	return access(path, F_OK) == 0;
}

static bool hkp_is_hermes_path(const char *node)
{
	struct stat st;

	if (!node || stat(node, &st) != 0 || !S_ISCHR(st.st_mode))
		return false;
	return hkp_is_hermes_rdev(st.st_rdev);
}

static bool hkp_is_hermes_fd(int fd)
{
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode))
		return false;
	return hkp_is_hermes_rdev(st.st_rdev);
}

static bool hkp_is_hermes_device(drmDevicePtr dev)
{
	for (int n = 0; n < DRM_NODE_MAX; n++) {
		if ((dev->available_nodes & (1 << n)) && hkp_is_hermes_path(dev->nodes[n]))
			return true;
	}
	return false;
}

/* The GPU entry in a device list: the configured render node, or the first
 * PCI device with a render node that is not Hermes-KMS. */
static drmDevicePtr hkp_find_gpu(drmDevicePtr *devs, int count)
{
	const char *want = getenv("HERMES_KMS_PAIR_GPU");

	for (int i = 0; i < count; i++) {
		drmDevicePtr d = devs[i];

		if (!d || d->bustype != DRM_BUS_PCI || !(d->available_nodes & (1 << DRM_NODE_RENDER)))
			continue;
		if (hkp_is_hermes_device(d))
			continue;
		if (want && *want) {
			char a[PATH_MAX], b[PATH_MAX];

			if (realpath(want, a) && realpath(d->nodes[DRM_NODE_RENDER], b) && strcmp(a, b) == 0)
				return d;
			continue;
		}
		return d;
	}
	return NULL;
}

/*
 * Report every Hermes-KMS device in the list as being on the GPU's PCI bus.
 * The bus and device info pointers point into the GPU entry, which lives in
 * the same list and is freed with it; drmFreeDevice() frees each entry as one
 * allocation, so the borrowed pointers are never freed twice.
 * Returns how many entries were rewritten. Exposed for tests.
 */
int hermes_kms_gpu_pair_rewrite(drmDevicePtr *devs, int count)
{
	drmDevicePtr gpu;
	int rewritten = 0;

	if (!devs || count <= 0)
		return 0;
	gpu = hkp_find_gpu(devs, count);
	if (!gpu) {
		hkp_log("no GPU render node found; leaving devices unchanged");
		return 0;
	}
	for (int i = 0; i < count; i++) {
		drmDevicePtr d = devs[i];

		if (!d || d == gpu || d->bustype != DRM_BUS_PLATFORM || !hkp_is_hermes_device(d))
			continue;
		d->bustype = DRM_BUS_PCI;
		d->businfo.pci = gpu->businfo.pci;
		d->deviceinfo.pci = gpu->deviceinfo.pci;
		rewritten++;
		hkp_log("pairing %s with GPU %s",
			(d->available_nodes & (1 << DRM_NODE_PRIMARY)) ? d->nodes[DRM_NODE_PRIMARY] : "?",
			gpu->nodes[DRM_NODE_RENDER]);
	}
	return rewritten;
}

/* ---- undoing libdrm's folding of Hermes-KMS cards ------------------------ */

#define HKP_MAX_CARDS 32
#define HKP_NODE_LEN 64

struct hkp_card {
	char primary[HKP_NODE_LEN];
	char render[HKP_NODE_LEN];
	dev_t rdev;
};

static const char *hkp_devdir(void)
{
	const char *dir = getenv("HERMES_KMS_PAIR_DEVDIR");
	return dir && *dir ? dir : "/dev/dri";
}

/* Every Hermes-KMS primary node in the DRM device directory, with its render node. */
static int hkp_hermes_cards(struct hkp_card *cards, int max)
{
	DIR *dir = opendir(hkp_devdir());
	struct dirent *ent;
	int count = 0;

	if (!dir)
		return 0;
	while ((ent = readdir(dir)) && count < max) {
		struct hkp_card *c = &cards[count];
		char path[PATH_MAX];
		struct stat st;
		DIR *rdir;
		struct dirent *rent;

		if (strncmp(ent->d_name, "card", 4) != 0 || !ent->d_name[4] ||
		    strspn(ent->d_name + 4, "0123456789") != strlen(ent->d_name + 4))
			continue;
		if (snprintf(c->primary, sizeof(c->primary), "%s/%s", hkp_devdir(), ent->d_name) >= (int)sizeof(c->primary))
			continue;
		if (stat(c->primary, &st) != 0 || !S_ISCHR(st.st_mode) || !hkp_is_hermes_rdev(st.st_rdev))
			continue;
		c->rdev = st.st_rdev;
		c->render[0] = '\0';
		snprintf(path, sizeof(path), "%s/dev/char/%u:%u/device/drm", hkp_sysfs(),
			 major(st.st_rdev), minor(st.st_rdev));
		rdir = opendir(path);
		while (rdir && (rent = readdir(rdir))) {
			if (strncmp(rent->d_name, "renderD", 7) == 0) {
				if (snprintf(c->render, sizeof(c->render), "%s/%s", hkp_devdir(), rent->d_name) >= (int)sizeof(c->render))
					c->render[0] = '\0';
				break;
			}
		}
		if (rdir)
			closedir(rdir);
		count++;
	}
	closedir(dir);
	return count;
}

static bool hkp_primary_listed(drmDevicePtr *devs, int count, dev_t rdev)
{
	for (int i = 0; i < count; i++) {
		struct stat st;

		if (devs[i] && (devs[i]->available_nodes & (1 << DRM_NODE_PRIMARY)) &&
		    stat(devs[i]->nodes[DRM_NODE_PRIMARY], &st) == 0 && st.st_rdev == rdev)
			return true;
	}
	return false;
}

/*
 * A drmDevice for one Hermes-KMS card, reported on the GPU's PCI bus. Built
 * as a single allocation like libdrm's own, so drmFreeDevice() (a plain
 * free()) releases it. Bus and device info are copied, not borrowed.
 */
static drmDevicePtr hkp_make_entry(const struct hkp_card *card, drmDevicePtr gpu)
{
	size_t off_nodes = (sizeof(drmDevice) + 15) & ~(size_t)15;
	size_t off_bus = (off_nodes + DRM_NODE_MAX * sizeof(char *) + 15) & ~(size_t)15;
	size_t off_info = (off_bus + sizeof(drmPciBusInfo) + 15) & ~(size_t)15;
	size_t off_names = (off_info + sizeof(drmPciDeviceInfo) + 15) & ~(size_t)15;
	char *block = calloc(1, off_names + DRM_NODE_MAX * HKP_NODE_LEN);
	drmDevicePtr dev;

	if (!block)
		return NULL;
	dev = (drmDevicePtr)block;
	dev->nodes = (char **)(block + off_nodes);
	for (int n = 0; n < DRM_NODE_MAX; n++)
		dev->nodes[n] = block + off_names + n * HKP_NODE_LEN;
	snprintf(dev->nodes[DRM_NODE_PRIMARY], HKP_NODE_LEN, "%s", card->primary);
	dev->available_nodes = 1 << DRM_NODE_PRIMARY;
	if (card->render[0]) {
		snprintf(dev->nodes[DRM_NODE_RENDER], HKP_NODE_LEN, "%s", card->render);
		dev->available_nodes |= 1 << DRM_NODE_RENDER;
	}
	dev->bustype = DRM_BUS_PCI;
	dev->businfo.pci = (drmPciBusInfoPtr)(block + off_bus);
	dev->deviceinfo.pci = (drmPciDeviceInfoPtr)(block + off_info);
	*dev->businfo.pci = *gpu->businfo.pci;
	*dev->deviceinfo.pci = *gpu->deviceinfo.pci;
	return dev;
}

/* How many Hermes-KMS cards are missing from a device list. Exposed for tests. */
int hermes_kms_gpu_pair_missing(drmDevicePtr *devs, int count)
{
	struct hkp_card cards[HKP_MAX_CARDS];
	int ncards = hkp_hermes_cards(cards, HKP_MAX_CARDS), missing = 0;

	if (!hkp_find_gpu(devs, count))
		return 0;
	for (int i = 0; i < ncards; i++)
		missing += !hkp_primary_listed(devs, count, cards[i].rdev);
	return missing;
}

/*
 * Append an entry for each Hermes-KMS card missing from devs[0..count),
 * within max. Returns how many were added. Exposed for tests.
 */
int hermes_kms_gpu_pair_unfold(drmDevicePtr *devs, int count, int max)
{
	struct hkp_card cards[HKP_MAX_CARDS];
	int ncards, added = 0;
	drmDevicePtr gpu;

	if (!devs || count <= 0)
		return 0;
	gpu = hkp_find_gpu(devs, count);
	if (!gpu)
		return 0;
	ncards = hkp_hermes_cards(cards, HKP_MAX_CARDS);
	for (int i = 0; i < ncards && count + added < max; i++) {
		drmDevicePtr dev;

		if (hkp_primary_listed(devs, count + added, cards[i].rdev))
			continue;
		dev = hkp_make_entry(&cards[i], gpu);
		if (!dev)
			break;
		devs[count + added++] = dev;
		hkp_log("adding folded card %s (render %s) paired with GPU %s",
			cards[i].primary, cards[i].render[0] ? cards[i].render : "-",
			gpu->nodes[DRM_NODE_RENDER]);
	}
	return added;
}

/* Is the code at `addr` in an object whose path matches HERMES_KMS_PAIR_CALLER? */
static bool hkp_caller_matches(const void *addr)
{
	const char *want = getenv("HERMES_KMS_PAIR_CALLER");
	Dl_info info;

	if (!want || !*want)
		want = "libkwin";
	if (strcmp(want, "*") == 0)
		return true;
	if (!dladdr(addr, &info) || !info.dli_fname)
		return false;
	return strstr(info.dli_fname, want) != NULL;
}

typedef int (*hkp_get_devices2_fn)(uint32_t, drmDevicePtr *, int);

__attribute__((visibility("default")))
int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
	static hkp_get_devices2_fn real;
	const void *caller = __builtin_return_address(0);
	int ret;

	if (!real)
		real = (hkp_get_devices2_fn)dlsym(RTLD_NEXT, "drmGetDevices2");
	if (!real) {
		errno = ENOSYS;
		return -ENOSYS;
	}
	if (!hkp_caller_matches(caller))
		return real(flags, devices, max_devices);

	if (!devices) {
		/* The "how many?" query: count the cards we will add back. */
		drmDevicePtr tmp[64];
		int n, missing;

		ret = real(flags, NULL, 0);
		if (ret <= 0)
			return ret;
		n = real(flags, tmp, 64);
		if (n <= 0)
			return ret;
		n = n < 64 ? n : 64;
		missing = hermes_kms_gpu_pair_missing(tmp, n);
		drmFreeDevices(tmp, n);
		return ret + missing;
	}

	ret = real(flags, devices, max_devices);
	if (ret > 0 && ret <= max_devices) {
		hermes_kms_gpu_pair_rewrite(devices, ret);
		ret += hermes_kms_gpu_pair_unfold(devices, ret, max_devices);
	} else if (ret > max_devices) {
		hermes_kms_gpu_pair_rewrite(devices, max_devices);
	}
	return ret;
}

/* The render node of the GPU to pair with, opened read-write. */
static int hkp_open_gpu_render(void)
{
	const char *want = getenv("HERMES_KMS_PAIR_GPU");
	drmDevicePtr devs[64];
	hkp_get_devices2_fn real = (hkp_get_devices2_fn)dlsym(RTLD_NEXT, "drmGetDevices2");
	char path[PATH_MAX] = "";
	int count, fd;

	if (want && *want) {
		snprintf(path, sizeof(path), "%s", want);
	} else if (real && (count = real(0, devs, 64)) > 0) {
		drmDevicePtr gpu = hkp_find_gpu(devs, count < 64 ? count : 64);

		if (gpu)
			snprintf(path, sizeof(path), "%s", gpu->nodes[DRM_NODE_RENDER]);
		drmFreeDevices(devs, count < 64 ? count : 64);
	}
	if (!path[0])
		return -1;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		hkp_log("cannot open GPU render node %s: %s", path, strerror(errno));
	return fd;
}

typedef struct gbm_device *(*hkp_gbm_create_fn)(int);
typedef int (*hkp_gbm_get_fd_fn)(struct gbm_device *);
typedef void (*hkp_gbm_destroy_fn)(struct gbm_device *);

__attribute__((visibility("default")))
struct gbm_device *gbm_create_device(int fd)
{
	static hkp_gbm_create_fn real;
	struct gbm_device *gbm;
	int render_fd;

	if (!real)
		real = (hkp_gbm_create_fn)dlsym(RTLD_NEXT, "gbm_create_device");
	if (!real)
		return NULL;
	if (!hkp_is_hermes_fd(fd) || !drmIsKMS(fd))
		return real(fd);

	render_fd = hkp_open_gpu_render();
	if (render_fd < 0)
		return real(fd);
	gbm = real(render_fd);
	if (!gbm) {
		close(render_fd);
		return real(fd);
	}

	pthread_mutex_lock(&hkp_lock);
	for (int i = 0; i < HKP_MAX_REDIRECTS; i++) {
		if (!hkp_redirects[i].gbm) {
			hkp_redirects[i] = (struct hkp_redirect){ gbm, fd, render_fd };
			pthread_mutex_unlock(&hkp_lock);
			hkp_log("GBM for Hermes-KMS card fd %d allocates on the GPU (render fd %d)", fd, render_fd);
			return gbm;
		}
	}
	pthread_mutex_unlock(&hkp_lock);
	/* No slot: undo, so gbm_device_get_fd() can never lie about an untracked device. */
	{
		hkp_gbm_destroy_fn destroy = (hkp_gbm_destroy_fn)dlsym(RTLD_NEXT, "gbm_device_destroy");

		if (destroy)
			destroy(gbm);
	}
	close(render_fd);
	return real(fd);
}

__attribute__((visibility("default")))
int gbm_device_get_fd(struct gbm_device *gbm)
{
	static hkp_gbm_get_fd_fn real;

	if (!real)
		real = (hkp_gbm_get_fd_fn)dlsym(RTLD_NEXT, "gbm_device_get_fd");
	/* Only the compositor creates dumb buffers through this fd; Mesa and
	 * libgbm keep seeing the render node they really allocate on. */
	if (!hkp_caller_matches(__builtin_return_address(0)))
		return real ? real(gbm) : -1;
	pthread_mutex_lock(&hkp_lock);
	for (int i = 0; i < HKP_MAX_REDIRECTS; i++) {
		if (gbm && hkp_redirects[i].gbm == gbm) {
			int fd = hkp_redirects[i].card_fd;

			pthread_mutex_unlock(&hkp_lock);
			return fd;
		}
	}
	pthread_mutex_unlock(&hkp_lock);
	return real ? real(gbm) : -1;
}

__attribute__((visibility("default")))
void gbm_device_destroy(struct gbm_device *gbm)
{
	static hkp_gbm_destroy_fn real;
	int render_fd = -1;

	if (!real)
		real = (hkp_gbm_destroy_fn)dlsym(RTLD_NEXT, "gbm_device_destroy");
	pthread_mutex_lock(&hkp_lock);
	for (int i = 0; i < HKP_MAX_REDIRECTS; i++) {
		if (gbm && hkp_redirects[i].gbm == gbm) {
			render_fd = hkp_redirects[i].render_fd;
			hkp_redirects[i] = (struct hkp_redirect){ 0 };
			break;
		}
	}
	pthread_mutex_unlock(&hkp_lock);
	if (real)
		real(gbm);
	if (render_fd >= 0)
		close(render_fd);
}


/* ---- tracing failed atomic commits on Hermes-KMS cards -------------------- */

static bool hkp_trace(void)
{
	const char *v = getenv("HERMES_KMS_PAIR_TRACE");
	return v && *v && strcmp(v, "0") != 0;
}

typedef int (*hkp_drm_ioctl_fn)(int, unsigned long, void *);
static __thread int hkp_in_trace;

static void hkp_trace_commit(int fd, const struct drm_mode_atomic *a, int err)
{
	static int printed;
	const uint32_t *objs = (const uint32_t *)(uintptr_t)a->objs_ptr;
	const uint32_t *counts = (const uint32_t *)(uintptr_t)a->count_props_ptr;
	const uint32_t *props = (const uint32_t *)(uintptr_t)a->props_ptr;
	const uint64_t *values = (const uint64_t *)(uintptr_t)a->prop_values_ptr;
	size_t k = 0;

	if (printed >= 5 || !objs || !counts || !props || !values)
		return;
	printed++;
	fprintf(stderr, "hermes-kms-gpu-pair: trace: atomic commit failed (%s), flags 0x%x, %u objects\n",
		strerror(err), a->flags, a->count_objs);
	for (uint32_t o = 0; o < a->count_objs; o++) {
		fprintf(stderr, "hermes-kms-gpu-pair: trace:   object %u:", objs[o]);
		for (uint32_t i = 0; i < counts[o]; i++, k++) {
			drmModePropertyPtr prop = drmModeGetProperty(fd, props[k]);
			const char *name = prop ? prop->name : "?";

			fprintf(stderr, " %s=%" PRIu64, name, values[k]);
			if (prop && strcmp(name, "FB_ID") == 0 && values[k]) {
				drmModeFB2Ptr fb = drmModeGetFB2(fd, (uint32_t)values[k]);

				if (fb) {
					fprintf(stderr, "(%ux%u fmt 0x%08x mod 0x%" PRIx64 ")", fb->width, fb->height,
						fb->pixel_format, fb->modifier);
					drmModeFreeFB2(fb);
				}
			} else if (prop && strcmp(name, "MODE_ID") == 0 && values[k]) {
				drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(fd, (uint32_t)values[k]);

				if (blob && blob->length >= sizeof(struct drm_mode_modeinfo)) {
					const struct drm_mode_modeinfo *m = blob->data;

					fprintf(stderr, "(%ux%u@%u)", m->hdisplay, m->vdisplay, m->vrefresh);
				}
				if (blob)
					drmModeFreePropertyBlob(blob);
			} else if (prop && (strncmp(name, "SRC_", 4) == 0)) {
				fprintf(stderr, "(%.2f)", values[k] / 65536.0);
			}
			if (prop)
				drmModeFreeProperty(prop);
		}
		fputc('\n', stderr);
	}
}

__attribute__((visibility("default")))
int drmIoctl(int fd, unsigned long request, void *arg)
{
	static hkp_drm_ioctl_fn real;
	int ret, err;

	if (!real)
		real = (hkp_drm_ioctl_fn)dlsym(RTLD_NEXT, "drmIoctl");
	if (!real) {
		errno = ENOSYS;
		return -1;
	}
	ret = real(fd, request, arg);
	err = errno;
	if (ret != 0 && request == DRM_IOCTL_MODE_ATOMIC && !hkp_in_trace && hkp_trace() && hkp_is_hermes_fd(fd)) {
		hkp_in_trace = 1;
		hkp_trace_commit(fd, arg, err);
		hkp_in_trace = 0;
	}
	errno = err;
	return ret;
}
