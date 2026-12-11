// SPDX-License-Identifier: GPL-2.0
/*
 * POC test tool for the HDR10PLUS_METADATA connector property.
 *
 * Lights up an HDMI connector in HDR10 (PQ, BT.2020) with a test pattern,
 * then updates HDR10+ metadata with every frame for a few seconds. Each
 * update is a commit without DRM_MODE_ATOMIC_ALLOW_MODESET, so a failure
 * means the driver wanted a full modeset for a metadata change.
 *
 * Run it from a text console (no compositor running):
 *   hdr10plus-test [/dev/dri/cardN] [connector-name] [seconds]
 *
 * Build: gcc -O2 -o hdr10plus-test hdr10plus-test.c $(pkg-config --cflags --libs libdrm)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Matches include/uapi/drm/drm_mode.h from the POC branch */
struct hdr10plus_metadata {
	uint8_t application_version;
	uint8_t targeted_system_display_max_luminance;
	uint8_t average_maxrgb;
	uint8_t distribution_values[9];
	uint8_t num_bezier_curve_anchors;
	uint8_t graphics_overlay_flag;
	uint8_t no_delay_flag;
	uint8_t pad0;
	uint16_t knee_point_x;
	uint16_t knee_point_y;
	uint8_t bezier_curve_anchors[9];
	uint8_t pad1[3];
};

/* Matches struct hdr_output_metadata (HDMI static metadata type 1) */
struct hdr_static {
	uint32_t metadata_type;
	uint8_t eotf, type;
	struct { uint16_t x, y; } primaries[3], white_point;
	uint16_t max_mastering, min_mastering, max_cll, max_fall;
};

static int fd;

static uint32_t prop_id(uint32_t obj, uint32_t type, const char *name,
			uint64_t *enum_val, const char *enum_name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj, type);
	uint32_t id = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);

		if (p && !strcmp(p->name, name)) {
			id = p->prop_id;
			for (int e = 0; enum_name && e < p->count_enums; e++)
				if (!strcmp(p->enums[e].name, enum_name))
					*enum_val = p->enums[e].value;
		}
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static void fill_metadata(struct hdr10plus_metadata *m, unsigned int frame)
{
	unsigned int phase = frame % 120;	/* ~2 s ramp at 60 Hz */

	memset(m, 0, sizeof(*m));
	m->application_version = 1;
	m->targeted_system_display_max_luminance = 10;
	m->average_maxrgb = phase < 60 ? phase * 4 : (120 - phase) * 4;
	for (int i = 0; i < 9; i++)
		m->distribution_values[i] = (i + 1) * 25 + phase / 4;
	m->num_bezier_curve_anchors = 9;
	m->knee_point_x = 200 + phase;
	m->knee_point_y = 300 + phase;
	for (int i = 0; i < 9; i++)
		m->bezier_curve_anchors[i] = (i + 1) * 25;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *want = argc > 2 ? argv[2] : NULL;
	int seconds = argc > 3 ? atoi(argv[3]) : 10;
	drmModeConnector *conn = NULL;
	char name[64];

	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0 || drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
	    drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
		perror(dev);
		return 1;
	}

	drmModeRes *res = drmModeGetResources(fd);

	for (int i = 0; res && i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		snprintf(name, sizeof(name), "%s-%u",
			 drmModeGetConnectorTypeName(conn->connector_type),
			 conn->connector_type_id);
		if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes &&
		    (want ? !strcmp(name, want) :
		     conn->connector_type == DRM_MODE_CONNECTOR_HDMIA))
			break;
		drmModeFreeConnector(conn);
		conn = NULL;
	}
	if (!conn) {
		fprintf(stderr, "no connected %s connector\n", want ? want : "HDMI-A");
		return 1;
	}

	uint64_t bt2020 = 0;
	uint32_t p_hdr10p = prop_id(conn->connector_id, DRM_MODE_OBJECT_CONNECTOR,
				    "HDR10PLUS_METADATA", NULL, NULL);
	uint32_t p_hdr = prop_id(conn->connector_id, DRM_MODE_OBJECT_CONNECTOR,
				 "HDR_OUTPUT_METADATA", NULL, NULL);
	uint32_t p_cs = prop_id(conn->connector_id, DRM_MODE_OBJECT_CONNECTOR,
				"Colorspace", &bt2020, "BT2020_RGB");
	uint32_t p_conn_crtc = prop_id(conn->connector_id, DRM_MODE_OBJECT_CONNECTOR,
				       "CRTC_ID", NULL, NULL);

	if (!p_hdr10p) {
		fprintf(stderr, "%s has no HDR10PLUS_METADATA property: not a POC kernel?\n", name);
		return 1;
	}

	/* First CRTC this connector can use, and its primary plane */
	drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[0]);
	int crtc_idx = __builtin_ctz(enc->possible_crtcs);
	uint32_t crtc = res->crtcs[crtc_idx], plane = 0;
	drmModePlaneRes *planes = drmModeGetPlaneResources(fd);

	for (uint32_t i = 0; !plane && i < planes->count_planes; i++) {
		drmModePlane *p = drmModeGetPlane(fd, planes->planes[i]);
		uint64_t type = 0;
		drmModeObjectProperties *props =
			drmModeObjectGetProperties(fd, p->plane_id, DRM_MODE_OBJECT_PLANE);

		for (uint32_t j = 0; j < props->count_props; j++) {
			drmModePropertyRes *pr = drmModeGetProperty(fd, props->props[j]);

			if (!strcmp(pr->name, "type"))
				type = props->prop_values[j];
			drmModeFreeProperty(pr);
		}
		if ((p->possible_crtcs & (1u << crtc_idx)) && type == DRM_PLANE_TYPE_PRIMARY)
			plane = p->plane_id;
		drmModeFreeObjectProperties(props);
		drmModeFreePlane(p);
	}

	drmModeModeInfo *mode = &conn->modes[0];

	for (int i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED)
			mode = &conn->modes[i];
	printf("%s: %s@%u, crtc %u, plane %u\n", name, mode->name, mode->vrefresh, crtc, plane);

	/* Grey ramp test pattern */
	struct drm_mode_create_dumb cd = { .width = mode->hdisplay,
					   .height = mode->vdisplay, .bpp = 32 };
	struct drm_mode_map_dumb md = { 0 };
	uint32_t fb;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd))
		return perror("create dumb"), 1;
	md.handle = cd.handle;
	drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md);
	uint32_t *px = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);

	for (uint32_t y = 0; y < cd.height; y++)
		for (uint32_t x = 0; x < cd.width; x++) {
			uint32_t v = x * 255 / cd.width;

			px[y * (cd.pitch / 4) + x] = v << 16 | v << 8 | v;
		}
	drmModeAddFB(fd, cd.width, cd.height, 24, 32, cd.pitch, cd.handle, &fb);

	/* PQ static metadata, needed for the sink to be in HDR mode at all */
	struct hdr_static hs = { .metadata_type = 0, .eotf = 2, .type = 0,
		.primaries = { { 35400, 14600 }, { 8500, 39850 }, { 6550, 2300 } },
		.white_point = { 15635, 16450 },
		.max_mastering = 1000, .min_mastering = 50,
		.max_cll = 1000, .max_fall = 400 };
	uint32_t hdr_blob, mode_blob, meta_blob;

	drmModeCreatePropertyBlob(fd, &hs, sizeof(hs), &hdr_blob);
	drmModeCreatePropertyBlob(fd, mode, sizeof(*mode), &mode_blob);

	struct hdr10plus_metadata m;

	fill_metadata(&m, 0);
	drmModeCreatePropertyBlob(fd, &m, sizeof(m), &meta_blob);

	drmModeAtomicReq *req = drmModeAtomicAlloc();

	drmModeAtomicAddProperty(req, conn->connector_id, p_conn_crtc, crtc);
	if (p_hdr)
		drmModeAtomicAddProperty(req, conn->connector_id, p_hdr, hdr_blob);
	if (p_cs)
		drmModeAtomicAddProperty(req, conn->connector_id, p_cs, bt2020);
	drmModeAtomicAddProperty(req, conn->connector_id, p_hdr10p, meta_blob);
	drmModeAtomicAddProperty(req, crtc,
				 prop_id(crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL, NULL),
				 mode_blob);
	drmModeAtomicAddProperty(req, crtc,
				 prop_id(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL, NULL), 1);
#define PP(n, v) drmModeAtomicAddProperty(req, plane, \
		prop_id(plane, DRM_MODE_OBJECT_PLANE, n, NULL, NULL), v)
	PP("FB_ID", fb);
	PP("CRTC_ID", crtc);
	PP("SRC_X", 0);
	PP("SRC_Y", 0);
	PP("SRC_W", (uint64_t)cd.width << 16);
	PP("SRC_H", (uint64_t)cd.height << 16);
	PP("CRTC_X", 0);
	PP("CRTC_Y", 0);
	PP("CRTC_W", cd.width);
	PP("CRTC_H", cd.height);

	if (drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL)) {
		perror("initial modeset");
		return 1;
	}
	drmModeAtomicFree(req);
	printf("HDR10 + HDR10+ on, check the TV's info menu now\n");

	/* Per-frame metadata updates, no modeset allowed */
	unsigned int frames = seconds * (mode->vrefresh ? mode->vrefresh : 60);
	unsigned int failures = 0;
	struct timespec t0, t1;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (unsigned int f = 1; f < frames; f++) {
		uint32_t old = meta_blob;

		fill_metadata(&m, f);
		drmModeCreatePropertyBlob(fd, &m, sizeof(m), &meta_blob);
		req = drmModeAtomicAlloc();
		drmModeAtomicAddProperty(req, conn->connector_id, p_hdr10p, meta_blob);
		if (drmModeAtomicCommit(fd, req, 0, NULL)) {
			if (!failures++)
				fprintf(stderr, "frame %u: metadata-only commit failed: %s\n",
					f, strerror(errno));
		}
		drmModeAtomicFree(req);
		drmModeDestroyPropertyBlob(fd, old);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);

	double secs = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;

	printf("%u updates in %.2f s (%.1f per second), %u failed\n",
	       frames - 1, secs, (frames - 1) / secs, failures);
	return failures ? 1 : 0;
}
