// DRM vblank-cadence probe for the guest: does the driver's vblank source advance the DRM vblank
// count, and how fast? This measures the source itself, not a commit path: DRM_IOCTL_WAIT_VBLANK with
// _DRM_VBLANK_RELATIVE blocks until the next vblank count change, which for our model is what
// kms_vblank_work_fn delivers through nv_rs_drm_cb_vblank -> drm_crtc_handle_vblank.
//
// It needs the vblank module parameter on, because with it off there is no vblank source (stock's rule,
// nvidia-drm-crtc.c:2650, and ours): drm_dev_has_vblank(dev) is false because drm_vblank_init is not
// called, so the ioctl answers EOPNOTSUPP.
//
// The crtc is taken to be the one the fbdev client enabled at load, which is crtc index 0.
//
// Build on the host, run in the guest:
//   gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-vblank-cadence docs/tests/drm-vblank-cadence.c
//   <guest cmd>: insmod the driver modules with vblank=1, then /repo/tmp/drm-measure/drm-vblank-cadence /dev/dri/card0

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>

#include <sys/ioctl.h>

#include <drm/drm.h>

#define CALLS 20

static long ms_since(struct timespec *t0)
{
	struct timespec t1;

	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (long)((t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000);
}

int main(int argc, char **argv)
{
	int fd;

	if (argc < 2) {
		printf("usage: %s /dev/dri/card0\n", argv[0]);
		return 1;
	}
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("open: %s\n", strerror(errno));
		return 1;
	}

	for (int i = 0; i < CALLS; i++) {
		union drm_wait_vblank vbl;
		struct timespec t0;

		memset(&vbl, 0, sizeof(vbl));
		vbl.request.type = _DRM_VBLANK_RELATIVE;
		vbl.request.sequence = 1;

		clock_gettime(CLOCK_MONOTONIC, &t0);
		if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl) != 0) {
			printf("  call %2d: %s (%d ms)\n", i + 1, strerror(errno), (int)ms_since(&t0));
			continue;
		}
		printf("  call %2d: ok, sequence=%u, %ld ms\n", i + 1, vbl.reply.sequence, ms_since(&t0));
	}
	return 0;
}
