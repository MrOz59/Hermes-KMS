// SPDX-License-Identifier: MIT
/* Unit test for hermes_kms_gpu_pair_rewrite() with a fake sysfs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <xf86drm.h>

int hermes_kms_gpu_pair_rewrite(drmDevicePtr *devs, int count);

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

	snprintf(path, sizeof(path), "rm -rf %s", root);
	if (system(path) != 0)
		failures++;
	if (failures)
		return 1;
	puts("hermes-kms-gpu-pair: all tests passed");
	return 0;
}
