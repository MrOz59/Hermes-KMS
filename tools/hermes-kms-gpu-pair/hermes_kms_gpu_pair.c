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
 */
#define _GNU_SOURCE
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
	ret = real(flags, devices, max_devices);
	/* devices == NULL is the "how many?" query: nothing to rewrite. */
	if (ret > 0 && devices && hkp_caller_matches(caller)) {
		int n = ret < max_devices ? ret : max_devices;

		hermes_kms_gpu_pair_rewrite(devices, n);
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
