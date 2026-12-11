// DRM composition-path probe for the guest: does a commit that carries a blend-mode value reach
// the driver's atomic check and the flush path, on both composition paths (window and cursor)?
//
// What user space can observe is the ioctl result. The composition method values are written into
// the pushbuffer and consumed by the GPU, so they are not readable from user space or from inside the
// guest; the encoding is pinned offline by docs/tests/drm-composition-encoding.py. This probe measures
// that the path runs: a value the mapping can produce is accepted, and a commit reaches
// nv_rs_crtc_atomic_flush without error.
//
// The crtc is enabled through the legacy SETCRTC ioctl, not through an atomic commit: kernel 7.3's uapi
// struct drm_mode_modeinfo has no mode id (drm_mode_convert_to_umode), so the atomic path cannot name a
// mode from user space. drm_mode_setcrtc builds a mode from the timings passed to it and matches it
// against the connector's mode list, and for an atomic driver it commits through the atomic helpers, so
// the driver's check and flush still run. After that the cursor plane is committed through the atomic
// ioctl, where the blend-mode property is what the probe is testing.
//
// Property attachment is read as in drm-plane-probe.c: the uapi has no property list per object, so a
// single-property TEST_ONLY commit is used - -ENOENT means the property is not attached to that object.
// Each plane has its own instance, so the name alone is not enough.
//
// Build on the host, run in the guest:
//   gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-composition-probe docs/tests/drm-composition-probe.c
//   <guest cmd>: insmod the driver modules, then /repo/tmp/drm-measure/drm-composition-probe /dev/dri/card0

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#define PROP_SCAN_MAX 2048
#define MAX_SETTINGS 64

#define FOURCC(a, b, c, d) \
	((unsigned int)(a) | ((unsigned int)(b) << 8) | ((unsigned int)(c) << 16) | ((unsigned int)(d) << 24))

static int fd;

struct prop {
	unsigned int id;
	unsigned int flags;
	char name[DRM_PROP_NAME_LEN + 1];
};

static struct prop props[PROP_SCAN_MAX];
static unsigned int nprops;

struct setting {
	unsigned int obj;
	unsigned int prop;
	unsigned long long value;
};

static struct setting settings[MAX_SETTINGS];
static unsigned int nsettings;

static int set_cap(unsigned long long cap, const char *what)
{
	struct drm_set_client_cap req = {0};

	req.capability = cap;
	req.value = 1;
	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &req) < 0) {
		printf("cap %s: %s\n", what, strerror(errno));
		return -1;
	}
	return 0;
}

static void stage(unsigned int obj, unsigned int prop, unsigned long long value)
{
	settings[nsettings++] = (struct setting){ obj, prop, value };
}

/* Allocation-size behavior: which scanout buffer sizes the model's KMS allocation path accepts.
 * The composition path needs one fb, so the probe reports where the allocation fails before using one.
 * Each success is destroyed again so the sweep does not hold on to memory. */
static void size_sweep(unsigned int w, unsigned int h)
{
	const unsigned int sizes[][2] = {
		{64, 64}, {256, 256}, {640, 480}, {1280, 720}, {1920, 1080}, {w, h}
	};

	printf("CREATE_DUMB sizes (bpp 32):\n");
	for (unsigned int i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		struct drm_mode_create_dumb d = {0};

		d.width = sizes[i][0];
		d.height = sizes[i][1];
		d.bpp = 32;
		if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d) < 0) {
			printf("  %ux%u: %s\n", sizes[i][0], sizes[i][1], strerror(errno));
			continue;
		}
		printf("  %ux%u: pitch=%u size=%llu handle=%u ok\n",
		       sizes[i][0], sizes[i][1], d.pitch, d.size, d.handle);
		struct drm_mode_destroy_dumb dd = {0};

		dd.handle = d.handle;
		if (ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd) < 0)
			printf("  destroy %u: %s\n", d.handle, strerror(errno));
	}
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

/* Instance of a named property attached to this object, found by the single-property TEST_ONLY test.
 * 0 means not attached. This resets the staged settings, so resolve properties before staging. */
static unsigned int attached_prop(unsigned int obj, const char *name)
{
	for (unsigned int p = 0; p < nprops; p++) {
		int ret;

		if (strcmp(props[p].name, name) != 0)
			continue;

		nsettings = 0;
		stage(obj, props[p].id, 0);
		ret = commit(DRM_MODE_ATOMIC_TEST_ONLY);
		if (ret == -ENOENT)
			continue;
		return props[p].id;
	}
	return 0;
}

static int prop_enums(unsigned int prop_id, char names[][16], long long vals[], int max)
{
	struct drm_mode_get_property prop = {0};
	struct drm_mode_property_enum enums[16];

	prop.prop_id = prop_id;
	prop.enum_blob_ptr = (unsigned long long)enums;
	prop.count_enum_blobs = max;
	if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0)
		return 0;
	for (int i = 0; i < (int)prop.count_enum_blobs; i++) {
		memset(names[i], 0, 16);
		memcpy(names[i], enums[i].name, DRM_PROP_NAME_LEN);
		vals[i] = (long long)enums[i].value;
	}
	return (int)prop.count_enum_blobs;
}

static int enum_index(long long vals[], int n, long long want)
{
	for (int i = 0; i < n; i++)
		if (vals[i] == want)
			return i;
	return -1;
}

int main(int argc, char **argv)
{
	struct drm_mode_card_res res = {0};
	unsigned int crtc_ids[64], conn_ids[64], plane_ids[64];
	unsigned int crtc_id, conn_id = 0, fb_id = 0;
	unsigned int primary_plane = 0, cursor_plane = 0;
	unsigned int w = 64, h = 64;
	struct drm_mode_modeinfo mode;
	unsigned int c_crtc, c_fb, c_blend, c_alpha;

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

	set_cap(DRM_CLIENT_CAP_ATOMIC, "atomic");
	set_cap(DRM_CLIENT_CAP_UNIVERSAL_PLANES, "universal planes");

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

	for (unsigned int id = 1; id <= PROP_SCAN_MAX; id++) {
		struct drm_mode_get_property prop = {0};

		prop.prop_id = id;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0)
			continue;
		props[nprops].id = id;
		props[nprops].flags = prop.flags;
		memcpy(props[nprops].name, prop.name, DRM_PROP_NAME_LEN);
		props[nprops].name[DRM_PROP_NAME_LEN] = 0;
		nprops++;
	}

	/* A mode is needed to make the crtc active. The model adds fallback modes when no EDID is read
	 * (nv_rs_conn_get_modes -> drm_add_modes_noedid), so a headless guest still has a mode list. */
	memset(&mode, 0, sizeof(mode));
	for (unsigned int c = 0; c < res.count_connectors; c++) {
		struct drm_mode_get_connector conn = {0};
		struct drm_mode_modeinfo modes[64];

		conn.connector_id = conn_ids[c];

		/* First call with count_modes = 0 is the documented force-probe: it runs the connector's
		 * get_modes (nv_rs_conn_get_modes), which adds fallback modes when no EDID is read. Without
		 * this call the connector's mode list is empty and the second call returns nothing. */
		conn.count_modes = 0;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) {
			printf("connector %u (probe): %s\n", conn_ids[c], strerror(errno));
			continue;
		}
		printf("connector %u: modes=%u connection=%d\n", conn.connector_id, conn.count_modes, conn.connection);
		if (conn.count_modes == 0)
			continue;

		/* The first call returns the counts in the same struct, so the second call would try to copy
		 * props and encoders into the null pointers left from the first call and fail with EFAULT.
		 * Only the modes are wanted, so the other counts are put back to 0. */
		conn.modes_ptr = (unsigned long long)modes;
		conn.count_modes = 64;
		conn.props_ptr = 0;
		conn.prop_values_ptr = 0;
		conn.count_props = 0;
		conn.encoders_ptr = 0;
		conn.count_encoders = 0;
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) {
			printf("connector %u (modes): %s\n", conn_ids[c], strerror(errno));
			continue;
		}
		if (conn.count_modes == 0)
			continue;

		conn_id = conn.connector_id;
		mode = modes[0];
		/* Use the smallest mode the connector reports: the fb has to cover the crtc, so a
		 * small mode keeps the allocation small and the commit path the same. */
		for (unsigned int m = 1; m < conn.count_modes; m++)
			if ((unsigned long long)modes[m].hdisplay * modes[m].vdisplay <
			    (unsigned long long)mode.hdisplay * mode.vdisplay)
				mode = modes[m];
		printf("picked smallest mode %s %ux%u from connector %u\n", mode.name, mode.hdisplay, mode.vdisplay, conn_id);
		w = mode.hdisplay;
		h = mode.vdisplay;
		break;
	}
	if (!conn_id) {
		printf("no connector with a mode: the crtc cannot be made active, path not exercised\n");
		return 1;
	}

	size_sweep(w, h);

	{
		struct drm_mode_create_dumb dumb = {0};
		struct drm_mode_fb_cmd2 fb = {0};

		printf("dumb request %ux%u bpp 32\n", w, h);
		dumb.width = w;
		dumb.height = h;
		dumb.bpp = 32;
		if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0) {
			perror("CREATE_DUMB");
			return 1;
		}
		fb.width = w;
		fb.height = h;
		fb.pitches[0] = dumb.pitch;
		fb.offsets[0] = 0;
		fb.pixel_format = FOURCC('A', 'R', '2', '4');
		fb.handles[0] = dumb.handle;
		fb.modifier[0] = DRM_FORMAT_MOD_INVALID;
		if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
			perror("ADDFB2");
			return 1;
		}
		fb_id = fb.fb_id;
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

			plane.plane_id = plane_ids[i];
			if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0)
				continue;
			if (plane.possible_crtcs != 1)		/* crtc index 0 */
				continue;
			if (plane.count_format_types == 1)
				cursor_plane = plane.plane_id;
			else
				primary_plane = plane.plane_id;
		}
	}
	if (!primary_plane || !cursor_plane) {
		printf("primary=%u cursor=%u: cannot build the commit\n", primary_plane, cursor_plane);
		return 1;
	}

	printf("crtc=%u connector=%u mode=%ux%u fb=%u primary_plane=%u cursor_plane=%u\n",
	       crtc_id, conn_id, w, h, fb_id, primary_plane, cursor_plane);

	/* Enable the crtc with the mode and the primary plane's fb. For an atomic driver this commits
	 * through the atomic helpers, so nv_rs_crtc_atomic_flush runs and the window composition methods
	 * are pushed with the primary layer's default composition (OPAQUE, depth 8). */
	{
		struct drm_mode_crtc setcrtc = {0};
		unsigned int connectors[1] = { conn_id };

		setcrtc.crtc_id = crtc_id;
		setcrtc.fb_id = fb_id;
		setcrtc.x = 0;
		setcrtc.y = 0;
		setcrtc.mode_valid = 1;
		setcrtc.mode = mode;
		setcrtc.set_connectors_ptr = (unsigned long long)connectors;
		setcrtc.count_connectors = 1;

		int ret = ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &setcrtc) == 0 ? 0 : -errno;

		printf("SETCRTC (window path): %s\n", ret == 0 ? "ok" : strerror(-ret));
		if (ret != 0)
			return 1;
	}

	/* Cursor plane through the atomic path. */
	c_crtc = attached_prop(cursor_plane, "CRTC_ID");
	c_fb = attached_prop(cursor_plane, "FB_ID");
	c_blend = attached_prop(cursor_plane, "pixel blend mode");
	c_alpha = attached_prop(cursor_plane, "alpha");

	printf("cursor %u: CRTC_ID=%u FB_ID=%u blend=%u alpha=%u\n",
	       cursor_plane, c_crtc, c_fb, c_blend, c_alpha);
	if (!c_crtc || !c_fb || !c_blend || !c_alpha) {
		printf("cursor plane is missing a property the commit needs\n");
		return 1;
	}

	char blend_names[16][16];
	long long blend_vals[16];
	int nblend = prop_enums(c_blend, blend_names, blend_vals, 16);
	int i_premult = enum_index(blend_vals, nblend, 2);	/* DRM_MODE_BLEND_PREMULTIPLY */
	int i_additive = enum_index(blend_vals, nblend, 3);	/* DRM_MODE_BLEND_ADDITIVE */

	printf("cursor blend-mode entries: %d\n", nblend);
	for (int i = 0; i < nblend; i++)
		printf("  %d %s\n", i, blend_names[i]);
	if (i_premult < 0 || i_additive < 0) {
		printf("the property does not expose both alpha entries; path not exercised\n");
		return 1;
	}

	/* Resolve the rectangle properties before staging: attached_prop() commits, which resets the
	 * staged settings. */
	unsigned int cu_srcx = attached_prop(cursor_plane, "SRC_X");
	unsigned int cu_srcy = attached_prop(cursor_plane, "SRC_Y");
	unsigned int cu_srcw = attached_prop(cursor_plane, "SRC_W");
	unsigned int cu_srch = attached_prop(cursor_plane, "SRC_H");
	unsigned int cu_crtcx = attached_prop(cursor_plane, "CRTC_X");
	unsigned int cu_crtcy = attached_prop(cursor_plane, "CRTC_Y");
	unsigned int cu_crtcw = attached_prop(cursor_plane, "CRTC_W");
	unsigned int cu_crtch = attached_prop(cursor_plane, "CRTC_H");

	nsettings = 0;
	stage(cursor_plane, c_crtc, crtc_id);
	stage(cursor_plane, c_fb, fb_id);
	stage(cursor_plane, cu_srcx, 0);
	stage(cursor_plane, cu_srcy, 0);
	stage(cursor_plane, cu_srcw, w);
	stage(cursor_plane, cu_srch, h);
	stage(cursor_plane, cu_crtcx, 0);
	stage(cursor_plane, cu_crtcy, 0);
	stage(cursor_plane, cu_crtcw, w);
	stage(cursor_plane, cu_crtch, h);
	stage(cursor_plane, c_alpha, 0x8000);		/* 16-bit alpha; the model takes alpha >> 8 */
	stage(cursor_plane, c_blend, blend_vals[i_premult]);

	int ret = commit(DRM_MODE_ATOMIC_TEST_ONLY);

	printf("cursor TEST_ONLY commit (%s = %lld): %s\n", blend_names[i_premult],
	       blend_vals[i_premult], ret == 0 ? "accepted" : strerror(-ret));

	ret = commit(0);
	printf("cursor commit (%s = %lld): %s\n", blend_names[i_premult], blend_vals[i_premult],
	       ret == 0 ? "ok" : strerror(-ret));
	if (ret != 0)
		return 1;

	/* Same objects, another value the property accepts, so the flush path runs again with a
	 * different composition value. */
	nsettings = 0;
	stage(cursor_plane, c_blend, blend_vals[i_additive]);
	ret = commit(0);
	printf("cursor commit (%s = %lld): %s\n", blend_names[i_additive], blend_vals[i_additive],
	       ret == 0 ? "ok" : strerror(-ret));

	return ret == 0 ? 0 : 1;
}
