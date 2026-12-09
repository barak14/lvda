/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../uapi/lvda.h"

#define EDID_BLOCK_LEN 128
#define EDID_LEN (2 * EDID_BLOCK_LEN)
#define TEST_NAME "LVDA Mode"

static int connector_name_matches(const drmModeConnector *conn, const char *name)
{
	char actual[LVDA_CONNECTOR_NAME_LEN];
	const char *type = drmModeGetConnectorTypeName(conn->connector_type);

	if (!type)
		return 0;
	snprintf(actual, sizeof(actual), "%s-%u", type, conn->connector_type_id);
	return strcmp(actual, name) == 0;
}

static uint32_t find_connector(int fd, const char *name)
{
	drmModeResPtr res = drmModeGetResources(fd);
	uint32_t id = 0;

	if (!res)
		return 0;
	for (int i = 0; i < res->count_connectors && !id; i++) {
		drmModeConnectorPtr conn = drmModeGetConnectorCurrent(fd, res->connectors[i]);

		if (!conn)
			continue;
		if (connector_name_matches(conn, name))
			id = conn->connector_id;
		drmModeFreeConnector(conn);
	}
	drmModeFreeResources(res);
	return id;
}

static int read_edid(int fd, uint32_t id, const char *name,
		     unsigned char edid[EDID_LEN], const char *stage)
{
	drmModeConnectorPtr conn = drmModeGetConnectorCurrent(fd, id);
	int rc = -1;

	if (!conn || conn->connection != DRM_MODE_CONNECTED) {
		fprintf(stderr, "%s: %s is not connected before reprobe\n", stage, name);
		drmModeFreeConnector(conn);
		return -1;
	}
	drmModeFreeConnector(conn);

	/* A forced connector probe publishes the driver's new EDID blob. */
	conn = drmModeGetConnector(fd, id);
	if (!conn) {
		fprintf(stderr, "%s: cannot probe %s: %s\n", stage, name, strerror(errno));
		return -1;
	}
	if (conn->connection != DRM_MODE_CONNECTED || !connector_name_matches(conn, name)) {
		fprintf(stderr, "%s: connector %s no longer connected under the same name\n",
			stage, name);
		goto out;
	}

	for (int i = 0; i < conn->count_props; i++) {
		drmModePropertyPtr prop = drmModeGetProperty(fd, conn->props[i]);

		if (!prop)
			continue;
		int is_edid = (prop->flags & DRM_MODE_PROP_BLOB) && !strcmp(prop->name, "EDID");
		drmModeFreeProperty(prop);
		if (!is_edid || !conn->prop_values[i])
			continue;

		drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(fd, conn->prop_values[i]);
		if (!blob)
			break;
		if (blob->length == EDID_LEN) {
			memcpy(edid, blob->data, EDID_LEN);
			rc = 0;
		}
		drmModeFreePropertyBlob(blob);
		break;
	}
	if (rc)
		fprintf(stderr, "%s: %s has no %u-byte EDID blob\n", stage, name,
			(unsigned)EDID_LEN);
out:
	drmModeFreeConnector(conn);
	return rc;
}

static int check_dtd(const unsigned char *edid, unsigned width, unsigned height,
		     unsigned refresh_mhz, const char *stage)
{
	const unsigned char *dtd = edid + 0x36;
	unsigned clock = dtd[0] | (dtd[1] << 8);
	unsigned hactive = dtd[2] | ((dtd[4] & 0xf0) << 4);
	unsigned vactive = dtd[5] | ((dtd[7] & 0xf0) << 4);
	unsigned htotal = hactive + (dtd[3] | ((dtd[4] & 0x0f) << 8));
	unsigned vtotal = vactive + (dtd[6] | ((dtd[7] & 0x0f) << 8));
	unsigned actual_mhz = htotal && vtotal ?
		(unsigned)(clock * 10000000ULL / (htotal * vtotal)) : 0;

	/* Allow 50 mHz for integer CVT-RB timings and the DTD's 10 kHz clock units. */
	if (hactive == width && vactive == height &&
	    actual_mhz + 50 >= refresh_mhz && actual_mhz <= refresh_mhz + 50)
		return 0;

	fprintf(stderr, "%s: first DTD is %ux%u at %u mHz, expected %ux%u at %u mHz\n",
		stage, hactive, vactive, actual_mhz, width, height, refresh_mhz);
	return -1;
}

static int has_hdr_pq(const unsigned char *edid)
{
	const unsigned char *cta = edid + EDID_BLOCK_LEN;
	unsigned end = cta[2];

	if (!edid[126] || cta[0] != 0x02 || end < 4 || end > 127)
		return 0;
	for (unsigned pos = 4; pos < end;) {
		unsigned header = cta[pos++];
		unsigned len = header & 0x1f;

		if (!header || pos + len > end)
			break;
		if ((header >> 5) == 7 && len >= 3 && cta[pos] == 0x06 &&
		    (cta[pos + 1] & (1u << 2)))
			return 1;
		pos += len;
	}
	return 0;
}

static int check_identity(const unsigned char *edid, const unsigned char *initial,
			  const struct lvda_add *add, const char *stage)
{
	static const unsigned char serial_zero[4];
	static const unsigned char name[] = "\0\0\0\xfc\0" TEST_NAME "\n";
	int named = 0;

	for (unsigned pos = 0x36; pos + 18 <= 126; pos += 18) {
		if (!memcmp(edid + pos, name, sizeof(name) - 1))
			named = 1;
	}
	if (!named || !memcmp(edid + 12, serial_zero, sizeof(serial_zero)) ||
	    memcmp(edid + 12, initial + 12, sizeof(serial_zero)) ||
	    edid[21] != (add->phys_width_mm + 5) / 10 ||
	    edid[22] != (add->phys_height_mm + 5) / 10) {
		fprintf(stderr, "%s: EDID monitor name, serial or physical size differs\n", stage);
		return -1;
	}
	return 0;
}

static int set_mode(int fd, const struct lvda_set_mode *mode, const char *stage)
{
	if (ioctl(fd, LVDA_IOC_SET_MODE, mode) == 0)
		return 0;
	fprintf(stderr, "%s: LVDA_IOC_SET_MODE: %s\n", stage, strerror(errno));
	return -1;
}

static int expect_einval(int fd, const struct lvda_set_mode *mode, const char *stage)
{
	int ret = ioctl(fd, LVDA_IOC_SET_MODE, mode);

	if (ret < 0 && errno == EINVAL)
		return 0;
	fprintf(stderr, "%s: LVDA_IOC_SET_MODE should fail with EINVAL, got %s\n",
		stage, ret < 0 ? strerror(errno) : "success");
	return -1;
}

static int check_invalid_requests(int fd, const struct lvda_set_mode *mode)
{
	struct lvda_set_mode bad;
	const struct {
		const char *stage;
		__u32 *field;
		__u32 value;
	} cases[] = {
		{ "invalid monitor ID", &bad.monitor_id, UINT32_MAX },
		{ "width below minimum", &bad.width, LVDA_DIM_MIN - 1 },
		{ "width above maximum", &bad.width, LVDA_DIM_MAX + 1 },
		{ "height below minimum", &bad.height, LVDA_DIM_MIN - 1 },
		{ "height above maximum", &bad.height, LVDA_DIM_MAX + 1 },
		{ "refresh below minimum", &bad.refresh_mhz, LVDA_REFRESH_MHZ_MIN - 1 },
		{ "refresh above maximum", &bad.refresh_mhz, LVDA_REFRESH_MHZ_MAX + 1 },
		{ "unknown flag", &bad.flags, 1u << 31 },
		{ "reserved[0] nonzero", &bad.reserved[0], 1 },
		{ "reserved[1] nonzero", &bad.reserved[1], 1 },
		{ "reserved[2] nonzero", &bad.reserved[2], 1 },
	};
	int rc = 0;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		bad = *mode;
		*cases[i].field = cases[i].value;
		if (expect_einval(fd, &bad, cases[i].stage))
			rc = -1;
	}
	return rc;
}

int main(void)
{
	struct lvda_add add = {
		.client_id = { 0x22, 0x35, 0x5a, 0xef },
		.width = 1920,
		.height = 1080,
		.refresh_mhz = 60000,
		.phys_width_mm = 487,
		.phys_height_mm = 278,
		.name = TEST_NAME,
	};
	struct lvda_set_mode mode = {
		.width = 1600,
		.height = 900,
		.refresh_mhz = 90000,
	};
	struct lvda_remove remove = { 0 };
	unsigned char initial[EDID_LEN], sdr[EDID_LEN], hdr[EDID_LEN], repeated[EDID_LEN];
	char card[64], name[LVDA_CONNECTOR_NAME_LEN + 1];
	int rc = EXIT_FAILURE;
	int fd = -1, other_fd = -1;
	int lvda_fd = open("/dev/lvda", O_RDWR);

	if (lvda_fd < 0) {
		if (errno == ENOENT || errno == EACCES) {
			printf("SKIP: /dev/lvda absent\n");
			return EXIT_SUCCESS;
		}
		fprintf(stderr, "open /dev/lvda: %s\n", strerror(errno));
		return EXIT_FAILURE;
	}
	if (ioctl(lvda_fd, LVDA_IOC_ADD, &add) < 0) {
		fprintf(stderr, "LVDA_IOC_ADD: %s\n", strerror(errno));
		goto out;
	}

	snprintf(card, sizeof(card), "/dev/dri/card%u", (unsigned)add.drm_card_minor);
	fd = open(card, O_RDWR);
	if (fd < 0) {
		if (errno == ENOENT || errno == EACCES) {
			printf("SKIP: cannot open %s: %s\n", card, strerror(errno));
			rc = EXIT_SUCCESS;
		} else {
			fprintf(stderr, "open %s: %s\n", card, strerror(errno));
		}
		goto out;
	}
	if (drmIsMaster(fd) != 1) {
		printf("SKIP: DRM master required to probe %s\n", card);
		rc = EXIT_SUCCESS;
		goto out;
	}

	memcpy(name, add.connector_name, LVDA_CONNECTOR_NAME_LEN);
	name[LVDA_CONNECTOR_NAME_LEN] = '\0';
	uint32_t id = find_connector(fd, name);
	if (!id) {
		fprintf(stderr, "ADD: connector %s not found on %s\n", name, card);
		goto out;
	}
	if (read_edid(fd, id, name, initial, "ADD") ||
	    check_dtd(initial, add.width, add.height, add.refresh_mhz, "ADD") ||
	    check_identity(initial, initial, &add, "ADD"))
		goto out;

	mode.monitor_id = add.monitor_id;
	if (set_mode(lvda_fd, &mode, "new size and refresh") ||
	    read_edid(fd, id, name, sdr, "new size and refresh") ||
	    check_dtd(sdr, mode.width, mode.height, mode.refresh_mhz, "new size and refresh") ||
	    check_identity(sdr, initial, &add, "new size and refresh"))
		goto out;
	if (!memcmp(initial, sdr, EDID_LEN) || has_hdr_pq(sdr)) {
		fprintf(stderr, "new size and refresh: expected a changed SDR EDID\n");
		goto out;
	}

	mode.flags = LVDA_F_HDR;
	if (set_mode(lvda_fd, &mode, "enable HDR") ||
	    read_edid(fd, id, name, hdr, "enable HDR") ||
	    check_dtd(hdr, mode.width, mode.height, mode.refresh_mhz, "enable HDR") ||
	    check_identity(hdr, initial, &add, "enable HDR"))
		goto out;
	if (!memcmp(sdr, hdr, EDID_LEN) || !has_hdr_pq(hdr)) {
		fprintf(stderr, "enable HDR: expected a changed EDID advertising HDR PQ\n");
		goto out;
	}

	if (set_mode(lvda_fd, &mode, "no-op") || read_edid(fd, id, name, repeated, "no-op"))
		goto out;
	if (memcmp(hdr, repeated, EDID_LEN)) {
		fprintf(stderr, "no-op: EDID changed\n");
		goto out;
	}

	other_fd = open("/dev/lvda", O_RDWR);
	if (other_fd < 0) {
		fprintf(stderr, "open second /dev/lvda fd: %s\n", strerror(errno));
		goto out;
	}
	mode.flags = 0;
	if (expect_einval(other_fd, &mode, "non-owner fd") ||
	    check_invalid_requests(lvda_fd, &mode) ||
	    read_edid(fd, id, name, repeated, "rejected requests"))
		goto out;
	if (memcmp(hdr, repeated, EDID_LEN)) {
		fprintf(stderr, "rejected requests: EDID changed\n");
		goto out;
	}

	remove.monitor_id = add.monitor_id;
	if (ioctl(lvda_fd, LVDA_IOC_REMOVE, &remove) < 0) {
		fprintf(stderr, "LVDA_IOC_REMOVE: %s\n", strerror(errno));
		goto out;
	}
	if (expect_einval(lvda_fd, &mode, "after REMOVE"))
		goto out;

	printf("PASS: set_mode (%s)\n", name);
	rc = EXIT_SUCCESS;
out:
	if (other_fd >= 0)
		close(other_fd);
	if (fd >= 0)
		close(fd);
	close(lvda_fd);
	return rc;
}
