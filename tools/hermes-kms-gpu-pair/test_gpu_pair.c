// SPDX-License-Identifier: MIT
/* Unit test for hermes_kms_gpu_pair_rewrite() with a fake sysfs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <xf86drm.h>

int hermes_kms_gpu_pair_rewrite(drmDevicePtr *devs, int count);
int hermes_kms_gpu_pair_missing(drmDevicePtr *devs, int count);
int hermes_kms_gpu_pair_unfold(drmDevicePtr *devs, int count, int max);
#include <stdbool.h>
bool hermes_kms_gpu_pair_strip_preload(const char *in, char *out, size_t size);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int main(void)
{
	/* /dev/null (1:3) plays a Hermes-KMS card, /dev/zero (1:5) the GPU render node,
	 * /dev/full (1:7) another platform device that is not Hermes-KMS. */
	char root[] = "/tmp/hkp-sysfs-XXXXXX";
	char path[512];
	FILE *f;

	if (!mkdtemp(root))
		return 2;
	snprintf(path, sizeof(path), "mkdir -p %s/dev/char/1:3/device", root);
	if (system(path) != 0)
		return 2;
	snprintf(path, sizeof(path), "%s/dev/char/1:3/device/hermes_kms_role", root);
	f = fopen(path, "w");
	fputs("session\n", f);
	fclose(f);
	setenv("HERMES_KMS_PAIR_SYSFS", root, 1);

	char kept[256];
	CHECK(hermes_kms_gpu_pair_strip_preload("/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "") == 0);
	CHECK(hermes_kms_gpu_pair_strip_preload("/a/x.so:/b/libhermes-kms-gpu-pair.so  /c/y.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "/a/x.so /c/y.so") == 0);
	CHECK(!hermes_kms_gpu_pair_strip_preload("/a/libhermes-kms-gpu-pair.so.1 /b/xlibhermes-kms-gpu-pair.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "/a/libhermes-kms-gpu-pair.so.1 /b/xlibhermes-kms-gpu-pair.so") == 0);
	/* Loaded by LD_PRELOAD for this test, the library has already left it. */
	CHECK(!getenv("LD_PRELOAD") || !strstr(getenv("LD_PRELOAD"), "libhermes-kms-gpu-pair.so"));

	drmPciBusInfo gpu_bus = { .domain = 0, .bus = 3, .dev = 0, .func = 0 };
	drmPciDeviceInfo gpu_info = { .vendor_id = 0x1002, .device_id = 0x7550 };
	char *gpu_nodes[DRM_NODE_MAX] = { 0 };
	char *hermes_nodes[DRM_NODE_MAX] = { 0 };
	char *other_nodes[DRM_NODE_MAX] = { 0 };
	gpu_nodes[DRM_NODE_RENDER] = "/dev/zero";
	hermes_nodes[DRM_NODE_PRIMARY] = "/dev/null";
	other_nodes[DRM_NODE_PRIMARY] = "/dev/full";

	drmDevice gpu = { .nodes = gpu_nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI };
	gpu.businfo.pci = &gpu_bus;
	gpu.deviceinfo.pci = &gpu_info;
	drmDevice hermes = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevice other = { .nodes = other_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list[] = { &hermes, &other, &gpu };

	CHECK(hermes_kms_gpu_pair_rewrite(list, 3) == 1);
	CHECK(hermes.bustype == DRM_BUS_PCI);
	CHECK(hermes.businfo.pci == &gpu_bus);
	CHECK(hermes.deviceinfo.pci == &gpu_info);
	CHECK(drmDevicesEqual(&hermes, &gpu) == 1);
	CHECK(other.bustype == DRM_BUS_PLATFORM);
	CHECK(drmDevicesEqual(&other, &gpu) == 0);

	/* An explicit GPU that isn't in the list: nothing changes. */
	drmDevice hermes2 = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list2[] = { &hermes2, &gpu };
	setenv("HERMES_KMS_PAIR_GPU", "/dev/random", 1);
	CHECK(hermes_kms_gpu_pair_rewrite(list2, 2) == 0);
	CHECK(hermes2.bustype == DRM_BUS_PLATFORM);
	/* The explicit GPU named correctly. */
	setenv("HERMES_KMS_PAIR_GPU", "/dev/zero", 1);
	CHECK(hermes_kms_gpu_pair_rewrite(list2, 2) == 1);
	unsetenv("HERMES_KMS_PAIR_GPU");

	/* No GPU at all: nothing changes. */
	drmDevice hermes3 = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list3[] = { &hermes3, &other };
	CHECK(hermes_kms_gpu_pair_rewrite(list3, 2) == 0);
	CHECK(hermes_kms_gpu_pair_rewrite(NULL, 0) == 0);

	/* Trace: a failed atomic ioctl on a "Hermes-KMS" fd is decoded and the
	 * caller still sees the original failure and errno. /dev/null is the
	 * fake card (sysfs 1:3 above); the real ioctl fails with ENOTTY. */
	{
		uint32_t objs[2] = { 38, 42 }, counts[2] = { 2, 1 }, props[3] = { 1, 2, 3 };
		uint64_t values[3] = { 1920, 1080, 0 };
		struct drm_mode_atomic a = {
			.flags = DRM_MODE_ATOMIC_TEST_ONLY, .count_objs = 2,
			.objs_ptr = (uintptr_t)objs, .count_props_ptr = (uintptr_t)counts,
			.props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)values,
		};
		int fd = open("/dev/null", O_RDWR);

		setenv("HERMES_KMS_PAIR_TRACE", "1", 1);
		errno = 0;
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		CHECK(errno == ENOTTY || errno == EINVAL);
		unsetenv("HERMES_KMS_PAIR_TRACE");
		close(fd);

		/* The trace probe may miss the sysfs marker and set ENOENT.
		 * Compare the error to the same ioctl with tracing disabled. */
		fd = open("/dev/zero", O_RDWR);
		if (fd < 0)
			return 2;
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		int original_errno = errno;
		setenv("HERMES_KMS_PAIR_TRACE", "1", 1);
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		CHECK(errno == original_errno);
		unsetenv("HERMES_KMS_PAIR_TRACE");
		close(fd);
	}

	/* Folding: libdrm returned one entry for card2 (card3 folded into it).
	 * Needs real device nodes, so it runs only where mknod is allowed (root). */
	{
		char dev[300], sys[620], cmd[1400];
		int can_mknod;

		snprintf(dev, sizeof(dev), "%s/dri", root);
		snprintf(cmd, sizeof(cmd), "mkdir -p %s && mkdir -p %s/dev/char/226:2/device/drm/renderD130 "
			 "%s/dev/char/226:3/device/drm/renderD131 && echo host > %s/dev/char/226:2/device/hermes_kms_role "
			 "&& echo session > %s/dev/char/226:3/device/hermes_kms_role", dev, root, root, root, root);
		if (system(cmd) != 0)
			return 2;
		snprintf(sys, sizeof(sys), "%s/card2", dev);
		can_mknod = mknod(sys, S_IFCHR | 0600, makedev(226, 2)) == 0;
		if (!can_mknod) {
			puts("hermes-kms-gpu-pair: folding test skipped (mknod not permitted)");
		} else {
			char p3[620], r128[620], r130[620], r131[620];

			snprintf(p3, sizeof(p3), "%s/card3", dev);
			snprintf(r128, sizeof(r128), "%s/renderD128", dev);
			snprintf(r130, sizeof(r130), "%s/renderD130", dev);
			snprintf(r131, sizeof(r131), "%s/renderD131", dev);
			if (mknod(p3, S_IFCHR | 0600, makedev(226, 3)) || mknod(r128, S_IFCHR | 0600, makedev(226, 128)) ||
			    mknod(r130, S_IFCHR | 0600, makedev(226, 130)) || mknod(r131, S_IFCHR | 0600, makedev(226, 131)))
				return 2;
			setenv("HERMES_KMS_PAIR_DEVDIR", dev, 1);

			char *fold_nodes[DRM_NODE_MAX] = { 0 };
			char *g_nodes[DRM_NODE_MAX] = { 0 };
			fold_nodes[DRM_NODE_PRIMARY] = sys;
			fold_nodes[DRM_NODE_RENDER] = r130;
			g_nodes[DRM_NODE_RENDER] = r128;
			drmDevice folded = { .nodes = fold_nodes, .bustype = DRM_BUS_PLATFORM,
					     .available_nodes = (1 << DRM_NODE_PRIMARY) | (1 << DRM_NODE_RENDER) };
			drmDevice g = { .nodes = g_nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI };
			g.businfo.pci = &gpu_bus;
			g.deviceinfo.pci = &gpu_info;
			drmDevicePtr fl[4] = { &folded, &g, NULL, NULL };

			CHECK(hermes_kms_gpu_pair_missing(fl, 2) == 1);
			CHECK(hermes_kms_gpu_pair_rewrite(fl, 2) == 1);
			CHECK(hermes_kms_gpu_pair_unfold(fl, 2, 2) == 0); /* no room */
			CHECK(hermes_kms_gpu_pair_unfold(fl, 2, 4) == 1);
			CHECK(fl[2] && strcmp(fl[2]->nodes[DRM_NODE_PRIMARY], p3) == 0);
			CHECK(fl[2] && strcmp(fl[2]->nodes[DRM_NODE_RENDER], r131) == 0);
			CHECK(fl[2] && fl[2]->bustype == DRM_BUS_PCI && drmDevicesEqual(fl[2], &g) == 1);
			CHECK(fl[2] && fl[2]->businfo.pci != &gpu_bus); /* copied, not borrowed */
			CHECK(hermes_kms_gpu_pair_missing(fl, 3) == 0);
			CHECK(hermes_kms_gpu_pair_unfold(fl, 3, 4) == 0); /* nothing left to add */
			drmFreeDevice(&fl[2]);
			CHECK(fl[2] == NULL);
			unsetenv("HERMES_KMS_PAIR_DEVDIR");
		}
	}

	snprintf(path, sizeof(path), "rm -rf %s", root);
	if (system(path) != 0)
		failures++;
	if (failures)
		return 1;
	puts("hermes-kms-gpu-pair: all tests passed");
	return 0;
}
