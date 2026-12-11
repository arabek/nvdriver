// DRM plane probe for the guest: per-plane formats plus per-plane property attachment.
//
// Two things are measured:
//   1. each plane's format list and whether any fourcc has alpha;
//   2. which property instances each plane has attached (alpha, pixel blend mode, rotation).
//
// Why attachment needs an ioctl call and not a getter: kernel 7.3's uapi
// struct drm_mode_card_res has no property list (only fb/crtc/connector/encoder), so
// property ids are found by scanning DRM_IOCTL_MODE_GETPROPERTY over ids 1..2048; the
// handler returns -ENOENT for ids that are not properties. GETPROPERTY reports a property's
// name and enum entries but never which objects it is attached to.
//
// Attachment is tested through the atomic path: drm_mode_atomic() resolves a property with
// drm_mode_obj_find_prop_id(obj, prop_id), which searches the object's own attached-property
// array and returns -ENOENT when the property is not attached to that object. So a TEST_ONLY
// commit that sets the property succeeds only for an attached property.
//
// The result keeps the two failure reasons apart: -ENOENT means not attached, any other
// errno means the property is attached but the value or the driver check rejected it.
//
// Each plane gets its own property instance (drm_plane_create_blend_mode_property() creates
// one per call), so a plane must be tested against every instance, not just the first.
//
// Limitation, measured 2026-12-11: the atomic path runs the driver's atomic check, so a
// property that IS attached on a stock primary plane with no crtc/fb reaches
// nvEvoComputeWindowScalingTapsC5 -> nvAssignScalerTaps, which divides by zero (the source
// size is 0) and panics the guest. Testing every property instead of these three hit that
// path on plane 64 through the core SRC_X property, which is attached to every plane. See
// docs/tests/drm-plane-properties.md.
//
// Alpha rule used here: the fourcc name starts with 'A' - the DRM core's has_alpha for the
// packed formats in question (ARGB8888, ABGR8888, ABGR2101010, ABGR16161616F, ARGB1555);
// the YUV formats have no alpha.
//
// Build on the host, run in the guest:
//   gcc -static -D__user= -I/usr/src/linux/include/uapi -o tmp/drm-measure/drm-plane-probe \
//       docs/tests/drm-plane-probe.c
//   <guest cmd>: insmod the driver modules, then /repo/tmp/drm-measure/drm-plane-probe /dev/dri/card0

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#define PROP_SCAN_MAX 2048

static int fd;

struct prop {
	unsigned int id;
	unsigned int flags;
	char name[DRM_PROP_NAME_LEN + 1];
	long long value;      /* a value this property accepts, for the attachment test */
	int testable;         /* value is valid for the atomic set path */
};

static struct prop props[PROP_SCAN_MAX];
static unsigned int nprops;

/* The two color properties are added for the COLOR_ENCODING / COLOR_RANGE parity check
 * (stock creates them on every plane, nvidia-drm-crtc.c:3233-3243). A TEST_ONLY commit with no
 * crtc and no fb does not reach the driver's plane check (the crtc loop in
 * nv_drm_plane_atomic_check has no crtc in the state), so this does not re-run the scaling-taps
 * divide-by-zero recorded in docs/tests/drm-plane-properties.md. */
static const char *tested_names[] = { "alpha", "pixel blend mode", "rotation",
                                       "COLOR_ENCODING", "COLOR_RANGE" };

static void fourcc(unsigned int f, char *out)
{
	out[0] = (char)(f & 0xff);
	out[1] = (char)((f >> 8) & 0xff);
	out[2] = (char)((f >> 16) & 0xff);
	out[3] = (char)((f >> 24) & 0xff);
	out[4] = 0;
}

static int has_alpha(const char *name)
{
	return name[0] == 'A';
}

static int name_tested(const char *name)
{
	for (unsigned int i = 0; i < sizeof(tested_names) / sizeof(tested_names[0]); i++) {
		if (strcmp(name, tested_names[i]) == 0)
			return 1;
	}
	return 0;
}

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

/* Second GETPROPERTY pass reads the entries; the first one is a value the property accepts. */
static void read_property_value(struct prop *p)
{
	struct drm_mode_get_property prop = {0};
	struct drm_mode_property_enum enums[64];
	unsigned long long values[64];

	if (p->flags & DRM_MODE_PROP_IMMUTABLE)
		return;

	prop.prop_id = p->id;

	if (p->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) {
		prop.enum_blob_ptr = (unsigned long long)enums;
		prop.count_enum_blobs = 64;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0 || prop.count_enum_blobs == 0)
			return;
		p->value = (long long)enums[0].value;
		p->testable = 1;
		return;
	}

	if (p->flags & DRM_MODE_PROP_RANGE) {
		prop.values_ptr = (unsigned long long)values;
		prop.count_values = 64;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0 || prop.count_values == 0)
			return;
		p->value = (long long)values[0];
		p->testable = 1;
	}
}

/* TEST_ONLY commit that sets one property on one object. -ENOENT means the property is not
 * attached to that object; another errno means it is attached but was rejected. */
static int property_attached(unsigned int plane_id, const struct prop *p)
{
	struct drm_mode_atomic atomic = {0};
	unsigned int obj_ids[1] = {plane_id};
	unsigned int prop_ids[1] = {p->id};
	unsigned int prop_counts[1] = {1};
	unsigned long long prop_values[1] = {(unsigned long long)p->value};

	atomic.flags = DRM_MODE_ATOMIC_TEST_ONLY;
	atomic.count_objs = 1;
	atomic.objs_ptr = (unsigned long long)obj_ids;
	atomic.count_props_ptr = (unsigned long long)prop_counts;
	atomic.props_ptr = (unsigned long long)prop_ids;
	atomic.prop_values_ptr = (unsigned long long)prop_values;

	if (ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &atomic) == 0)
		return 0;
	return -errno;
}

int main(int argc, char **argv)
{
	struct drm_mode_card_res res = {0};
	struct drm_mode_get_plane_res pres = {0};
	unsigned int plane_ids[64];
	unsigned int crtc_ids[64];

	if (argc < 2) {
		printf("usage: %s /dev/dri/card0\n", argv[0]);
		return 2;
	}

	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	/* Without these caps the kernel advertises only overlay planes, so a driver
	 * with just primary + cursor planes reports planes=0. */
	set_cap(DRM_CLIENT_CAP_UNIVERSAL_PLANES, "universal planes");
	set_cap(DRM_CLIENT_CAP_ATOMIC, "atomic");
	set_cap(DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, "cursor hotspot");

	res.crtc_id_ptr = (unsigned long long)crtc_ids;
	res.count_crtcs = 64;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("GETRESOURCES");
		return 1;
	}
	printf("crtcs=%u connectors=%u\n", res.count_crtcs, res.count_connectors);

	/* uapi has no property list in this kernel: scan ids. */
	for (unsigned int id = 1; id <= PROP_SCAN_MAX; id++) {
		struct drm_mode_get_property prop = {0};

		prop.prop_id = id;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &prop) < 0)
			continue;

		props[nprops].id = id;
		props[nprops].flags = prop.flags;
		memcpy(props[nprops].name, prop.name, DRM_PROP_NAME_LEN);
		read_property_value(&props[nprops]);
		nprops++;
	}

	printf("properties=%u\n", nprops);

	pres.plane_id_ptr = (unsigned long long)plane_ids;
	pres.count_planes = 64;
	if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) < 0) {
		perror("GETPLANERESOURCES");
		return 1;
	}
	printf("planes=%u\n", pres.count_planes);

	for (unsigned int i = 0; i < pres.count_planes; i++) {
		struct drm_mode_get_plane plane = {0};
		unsigned int formats[64];
		char name[5];
		int alpha = 0;

		plane.plane_id = plane_ids[i];
		plane.format_type_ptr = (unsigned long long)formats;
		plane.count_format_types = 64;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane) < 0) {
			perror("GETPLANE");
			continue;
		}

		for (unsigned int j = 0; j < plane.count_format_types; j++) {
			fourcc(formats[j], name);
			if (has_alpha(name))
				alpha = 1;
			printf("  plane %u format %s\n", plane.plane_id, name);
		}

		printf("plane %u: formats=%u alpha=%s possible_crtcs=0x%x",
		       plane.plane_id, plane.count_format_types,
		       alpha ? "yes" : "no", plane.possible_crtcs);

		for (unsigned int k = 0; k < nprops; k++) {
			if (!name_tested(props[k].name))
				continue;

			int rc = props[k].testable ? property_attached(plane.plane_id, &props[k]) : -1;

			printf(" %s:%u=%s", props[k].name, props[k].id,
			       rc == 0 ? "attached" : (rc == -2 ? "not-attached" : "rejected"));
		}
		printf("\n");
	}

	return 0;
}
