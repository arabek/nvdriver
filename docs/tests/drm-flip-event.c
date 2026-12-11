// DRM flip-event probe for the guest: does a commit that asks for a page-flip event deliver it, and
// does the commit itself wait for a vblank before returning?
//
// This is the commit-path shape, not a property. Stock's commit is its own implementation
// (mode_config.funcs.atomic_commit = nv_drm_atomic_commit, nvidia-drm-drv.c:155): it applies the
// config, then delivers the flip event right away when the vblank module parameter is off
// (nv_drm_crtc_send_vblank_event, nvidia-drm-modeset.c:888-895; the default is off,
// nvidia-drm-os-interface.c:47), and waits only for its flip queue to drain (3 s, line 917-924). It
// never waits for a DRM vblank count to change.
//
// Ours used the core helper (atomic_commit = drm_atomic_helper_commit), whose commit tail calls
// drm_atomic_helper_wait_for_vblanks (1 s, WARN on timeout) and armed the event on the core's vblank
// (nv_rs_crtc_atomic_flush). That is the divergence this probe measured. As of 2026-12-11 our module
// registers its own commit (nv_rs_atomic_commit) mirroring stock's shape, and the event is armed on
// the core vblank only when the vblank module parameter is on, so this probe checks that the arms now
// agree: the commit returns without a vblank wait and the event arrives at the point the flip
// completes. The commit duration is printed because the wait showed up there as 1 s.
//
// Build on the host, run in the guest:
//   gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-flip-event docs/tests/drm-flip-event.c
//   <guest cmd>: insmod the driver modules, then /repo/tmp/drm-measure/drm-flip-event /dev/dri/card0

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#define MAX_SETTINGS 64

static int fd;

struct setting {
	unsigned int obj;
	unsigned int prop;
	unsigned long long value;
};

static struct setting settings[MAX_SETTINGS];
static unsigned int nsettings;

/* Core plane properties (CRTC_ID, FB_ID, SRC_*, CRTC_*) are attached per object, so they
 * are read from the object's own property list, not from a global GETPROPERTY scan:
 * this run's scan sees only the properties created by drm_property_create, and CRTC_ID is
 * not among them. Two calls: count, then copy. */
/* Property ids come from the global GETPROPERTY scan. The response struct must be
 * zeroed on every call: the ioctl writes count_enum_blobs back into it, so a reused struct
 * makes the next call copy enums into a null enum_blob_ptr and fail with EFAULT. */
static unsigned int prop_id_by_name(const char *name)
{
	for (unsigned int id = 1; id <= 2048; id++) {
		struct drm_mode_get_property prop = {0};

		prop.prop_id = id;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0)
			continue;
		if (strncmp((char *)prop.name, name, DRM_PROP_NAME_LEN) == 0)
			return id;
	}
	return 0;
}

static void stage(unsigned int obj, unsigned int prop, unsigned long long value)
{
	settings[nsettings++] = (struct setting){ obj, prop, value };
}

static int commit(unsigned int flags)
{
	unsigned int objs[MAX_SETTINGS], counts[MAX_SETTINGS];
	unsigned int prop_ids[MAX_SETTINGS];
	unsigned long long values[MAX_SETTINGS];
	unsigned int nobjs = 0, i = 0;

	while (i < nsettings) {
		unsigned int start = i;

		objs[nobjs] = settings[i].obj;
		while (i < nsettings && settings[i].obj == objs[nobjs]) {
			prop_ids[i] = settings[i].prop;
			values[i] = settings[i].value;
			i++;
		}
		counts[nobjs] = i - start;
		nobjs++;
	}

	struct drm_mode_atomic atomic = {0};

	atomic.flags = flags;
	atomic.count_objs = nobjs;
	atomic.objs_ptr = (unsigned long long)objs;
	atomic.count_props_ptr = (unsigned long long)counts;
	atomic.props_ptr = (unsigned long long)prop_ids;
	atomic.prop_values_ptr = (unsigned long long)values;

	if (ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &atomic) == 0)
		return 0;
	return -errno;
}

/* One pending event, read without blocking. Returns 1 if an event was read. */
static int read_event(const char *when)
{
	struct pollfd pfd = { fd, POLLIN, 0 };
	unsigned char buf[64];
	ssize_t n;

	if (poll(&pfd, 1, 0) <= 0)
		return 0;
	n = read(fd, buf, sizeof(buf));
	if (n < (ssize_t)sizeof(struct drm_event))
		return 0;
	struct drm_event ev;

	memcpy(&ev, buf, sizeof(ev));
	printf("  event %s: type=0x%x len=%u\n", when, ev.type, ev.length);
	return 1;
}

int main(int argc, char **argv)
{
	struct drm_mode_card_res res = {0};
	unsigned int crtc_ids[64], conn_ids[64], plane_ids[64];
	unsigned int crtc_id, conn_id = 0, fb_id = 0, cursor_fb_id = 0;
	unsigned int primary_plane = 0, cursor_plane = 0;
	unsigned int primary_fmt = 0, cursor_fmt = 0;
	unsigned int w = 64, h = 64;
	struct drm_mode_modeinfo mode;

	if (argc < 2) {
		printf("usage: %s /dev/dri/card0\n", argv[0]);
		return 2;
	}

	/* Unbuffered so stdout and stderr stay in order in the guest log. */
	setvbuf(stdout, NULL, _IONBF, 0);

	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	struct drm_set_client_cap cap = {0};

	cap.capability = DRM_CLIENT_CAP_ATOMIC;
	cap.value = 1;
	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0)
		printf("cap atomic: %s\n", strerror(errno));
	cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0)
		printf("cap planes: %s\n", strerror(errno));

	res.crtc_id_ptr = (unsigned long long)crtc_ids;
	res.count_crtcs = 64;
	res.connector_id_ptr = (unsigned long long)conn_ids;
	res.count_connectors = 64;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("GETRESOURCES");
		return 1;
	}
	if (res.count_crtcs == 0) {
		printf("no crtc\n");
		return 1;
	}
	crtc_id = crtc_ids[0];

	memset(&mode, 0, sizeof(mode));
	for (unsigned int c = 0; c < res.count_connectors; c++) {
		struct drm_mode_get_connector conn = {0};
		struct drm_mode_modeinfo modes[64];

		conn.connector_id = conn_ids[c];
		/* count_modes = 0 is the documented force-probe; the second call copies the list. */
		conn.count_modes = 0;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
			continue;
		if (conn.count_modes == 0)
			continue;
		conn.modes_ptr = (unsigned long long)modes;
		conn.count_modes = 64;
		conn.props_ptr = 0;
		conn.prop_values_ptr = 0;
		conn.count_props = 0;
		conn.encoders_ptr = 0;
		conn.count_encoders = 0;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
			continue;
		if (conn.count_modes == 0)
			continue;

		conn_id = conn.connector_id;
		mode = modes[0];
		for (unsigned int m = 1; m < conn.count_modes; m++)
			if ((unsigned long long)modes[m].hdisplay * modes[m].vdisplay <
			    (unsigned long long)mode.hdisplay * mode.vdisplay)
				mode = modes[m];
		w = mode.hdisplay;
		h = mode.vdisplay;
		printf("connector %u: mode %ux%u connection=%d\n", conn_id, w, h, conn.connection);
		break;
	}
	if (!conn_id) {
		printf("no connector with a mode: the crtc cannot be made active\n");
		return 1;
	}

	{
		struct drm_mode_get_plane_res pres = {0};

		pres.plane_id_ptr = (unsigned long long)plane_ids;
		pres.count_planes = 64;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) < 0) {
			perror("GETPLANERESOURCES");
			return 1;
		}
		for (unsigned int i = 0; i < pres.count_planes; i++) {
			struct drm_mode_get_plane plane = {0};
			unsigned int fmts[32];

			plane.plane_id = plane_ids[i];
			plane.count_format_types = 0;
			if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0)
				continue;
			plane.format_type_ptr = (unsigned long long)fmts;
			plane.count_format_types = 32;
			if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0)
				continue;
			if (plane.possible_crtcs != 1)
				continue;
			if (plane.count_format_types == 1) {
				cursor_plane = plane.plane_id;
				cursor_fmt = fmts[0];
			} else {
				primary_plane = plane.plane_id;
				primary_fmt = fmts[0];
			}
		}
	}
	if (!primary_plane || !cursor_plane) {
		printf("primary=%u cursor=%u: cannot build the commit\n", primary_plane, cursor_plane);
		return 1;
	}

	{
		struct drm_mode_create_dumb d = {0};
		struct drm_mode_fb_cmd2 fb = {0};

		d.width = w;
		d.height = h;
		d.bpp = 32;
		if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d) < 0) {
			printf("CREATE_DUMB primary: %s\n", strerror(errno));
			return 1;
		}
		fb.width = w;
		fb.height = h;
		fb.pitches[0] = d.pitch;
		fb.pixel_format = primary_fmt;
		fb.handles[0] = d.handle;
		fb.flags = DRM_MODE_FB_MODIFIERS;
		fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
		if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
			printf("ADDFB2 primary: %s\n", strerror(errno));
			return 1;
		}
		fb_id = fb.fb_id;

		d.width = 64;
		d.height = 64;
		if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d) < 0) {
			printf("CREATE_DUMB cursor: %s\n", strerror(errno));
			return 1;
		}
		fb.width = 64;
		fb.height = 64;
		fb.pitches[0] = d.pitch;
		fb.pixel_format = cursor_fmt;
		fb.handles[0] = d.handle;
		if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
			printf("ADDFB2 cursor: %s\n", strerror(errno));
			return 1;
		}
		cursor_fb_id = fb.fb_id;
	}

	/* Enable the crtc first, without asking for an event, so the event commit is a plane-only
	 * change on an active crtc. This commit is the one that can wait for a vblank. */
	{
		struct drm_mode_crtc setcrtc = {0};
		unsigned int connectors[1] = { conn_id };

		setcrtc.crtc_id = crtc_id;
		setcrtc.fb_id = fb_id;
		setcrtc.mode_valid = 1;
		setcrtc.mode = mode;
		setcrtc.set_connectors_ptr = (unsigned long long)connectors;
		setcrtc.count_connectors = 1;

		int ret = ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &setcrtc) == 0 ? 0 : -errno;

		printf("SETCRTC: %s\n", ret == 0 ? "ok" : strerror(-ret));
		if (ret != 0)
			return 1;
	}

	unsigned int p_crtc = prop_id_by_name("CRTC_ID");
	unsigned int p_fb = prop_id_by_name("FB_ID");
	unsigned int p_srcx = prop_id_by_name("SRC_X");
	unsigned int p_srcy = prop_id_by_name("SRC_Y");
	unsigned int p_srcw = prop_id_by_name("SRC_W");
	unsigned int p_srch = prop_id_by_name("SRC_H");
	unsigned int p_crtcx = prop_id_by_name("CRTC_X");
	unsigned int p_crtcy = prop_id_by_name("CRTC_Y");
	unsigned int p_crtcw = prop_id_by_name("CRTC_W");
	unsigned int p_crtch = prop_id_by_name("CRTC_H");

	printf("resolved plane properties: CRTC_ID=%u FB_ID=%u SRC_X=%u CRTC_H=%u\n",
	       p_crtc, p_fb, p_srcx, p_crtch);
	if (!p_crtc || !p_fb || !p_srcx || !p_crtch) {
		printf("plane properties missing: CRTC_ID=%u FB_ID=%u SRC_X=%u CRTC_H=%u\n",
		       p_crtc, p_fb, p_srcx, p_crtch);
		return 1;
	}

	nsettings = 0;
	stage(cursor_plane, p_crtc, crtc_id);
	stage(cursor_plane, p_fb, cursor_fb_id);
	stage(cursor_plane, p_srcx, 0);
	stage(cursor_plane, p_srcy, 0);
	stage(cursor_plane, p_srcw, 64ULL << 16);
	stage(cursor_plane, p_srch, 64ULL << 16);
	stage(cursor_plane, p_crtcx, 0);
	stage(cursor_plane, p_crtcy, 0);
	stage(cursor_plane, p_crtcw, 64);
	stage(cursor_plane, p_crtch, 64);

	printf("event commit (cursor plane on crtc %u, plane %u):\n", crtc_id, cursor_plane);
	struct timespec t0, t1;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	int ret = commit(DRM_MODE_PAGE_FLIP_EVENT);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	printf("  commit returned: %s in %ld ms\n", ret == 0 ? "ok" : strerror(-ret),
	       (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
	if (ret == -EINVAL) {
		printf("  the core needs a crtc in the state for the event flag\n");
		return 1;
	}

	/* Stock's rule delivers at this point when the vblank parameter is off; ours delivers only
	 * when a vblank reaches the core, so the wait below is what separates the arms. */
	int got = 0;

	for (int i = 0; i < 30 && !got; i++) {
		struct pollfd pfd = { fd, POLLIN, 0 };

		if (poll(&pfd, 1, 100) > 0)
			got = read_event("after commit");
	}
	printf("flip event: %s\n", got ? "delivered" : "not delivered within 3 s");

	/* Second commit, same state: on our arm this is another chance for the core to wait for a
	 * vblank; on stock's arm the flip queue is empty so the commit returns at once. */
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ret = commit(DRM_MODE_PAGE_FLIP_EVENT);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("second event commit: %s in %ld ms\n", ret == 0 ? "ok" : strerror(-ret),
	       (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
	got = 0;
	for (int i = 0; i < 30 && !got; i++) {
		struct pollfd pfd = { fd, POLLIN, 0 };

		if (poll(&pfd, 1, 100) > 0)
			got = read_event("after second commit");
	}
	printf("second flip event: %s\n", got ? "delivered" : "not delivered within 3 s");
	return 0;
}
