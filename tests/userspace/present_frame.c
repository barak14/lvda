/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Presentation events: LVDA_DRM_WAIT_PRESENT and LVDA_DRM_GET_FRAME.
 *
 *   - before any modeset, GET_FRAME reports EMPTY;
 *   - after a modeset it exports the presented framebuffer, and the DMA-BUF
 *     is the same buffer the client scanned out (same dma-buf inode);
 *   - a blocked WAIT_PRESENT wakes when a queued page flip completes, and
 *     the frame then exported is the flipped-to buffer;
 *   - with no commits, WAIT_PRESENT times out after ~timeout_ms;
 *   - a buffer PRIME-imported from another card (vgem in the VM) is exported
 *     as its original DMA-BUF (zero-copy);
 *   - protocol 2.4: a submitted but unpresented flip sets
 *     LVDA_PRESENT_PENDING, which clears once it is presented;
 *   - protocol 2.4: GET_FRAME exports per-plane write fences on request:
 *     -1 for an idle buffer, a live sync_file for a vgem write fence that
 *     signals with it; a caller built against the 112-byte 2.3 struct still
 *     works and receives no fences;
 *   - protocol 2.5: cursor-only commits and same-buffer re-commits advance
 *     only the presentation sequence; primary flips advance both counters;
 *     a frame waiter ignores the cursor commit and wakes on the primary flip;
 *     a 32-byte 2.4 WAIT_PRESENT caller still waits on all presentations;
 *   - bad input is rejected; turning the CRTC off makes GET_FRAME EMPTY.
 *
 * Needs root (CAP_SYS_ADMIN, DRM master). Skips with success otherwise.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_mode.h>
#include <drm_fourcc.h>

#include "../../uapi/lvda.h"

static int fd = -1;
static int failures;
static uint32_t crtc_id, plane_id, conn_id;
static drmModeModeInfo mode;

static int check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
	return ok;
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint32_t prop_id(uint32_t obj, uint32_t type, const char *name)
{
	drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, obj, type);
	uint32_t found = 0;

	for (uint32_t i = 0; props && i < props->count_props && !found; i++) {
		drmModePropertyPtr p = drmModeGetProperty(fd, props->props[i]);

		if (p && strcmp(p->name, name) == 0)
			found = props->props[i];
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return found;
}

static uint64_t prop_val(uint32_t obj, uint32_t type, const char *name)
{
	drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, obj, type);
	uint64_t val = 0;

	for (uint32_t i = 0; props && i < props->count_props; i++) {
		drmModePropertyPtr p = drmModeGetProperty(fd, props->props[i]);

		if (p && strcmp(p->name, name) == 0)
			val = props->prop_values[i];
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return val;
}

static ino_t inode_of(int f)
{
	struct stat st;

	return fstat(f, &st) == 0 ? st.st_ino : 0;
}

static int get_frame_req(struct lvda_frame *fr, uint32_t request)
{
	memset(fr, 0, sizeof(*fr));
	fr->crtc_id = crtc_id;
	fr->request = request;
	return ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME, fr);
}

static int get_frame(struct lvda_frame *fr)
{
	return get_frame_req(fr, 0);
}

static void close_frame(struct lvda_frame *fr)
{
	for (unsigned int i = 0; i < LVDA_FRAME_MAX_PLANES; i++) {
		if (fr->dma_buf_fds[i] >= 0)
			close(fr->dma_buf_fds[i]);
		if ((fr->flags & LVDA_FRAME_SYNC_FILES) && fr->sync_file_fds[i] >= 0)
			close(fr->sync_file_fds[i]);
	}
}

/* lvda_frame as a protocol 2.3 binary sees it: the first 112 bytes. */
struct lvda_frame_v23 {
	uint32_t crtc_id, flags;
	uint64_t sequence, timestamp_ns, modifier;
	uint32_t width, height, fourcc, plane_count;
	int32_t dma_buf_fds[4];
	uint32_t pitches[4], offsets[4], reserved[4];
};
_Static_assert(sizeof(struct lvda_frame_v23) == 112, "2.3 lvda_frame size");
#define DRM_IOCTL_LVDA_GET_FRAME_V23 \
	_IOWR(LVDA_DRM_IOCTL_BASE, LVDA_DRM_COMMAND_BASE + LVDA_DRM_GET_FRAME, \
	      struct lvda_frame_v23)

struct lvda_wait_present_v24 {
	uint32_t crtc_id, timeout_ms;
	uint64_t sequence, timestamp_ns;
	uint32_t flags, reserved;
};
_Static_assert(sizeof(struct lvda_wait_present_v24) == 32, "2.4 lvda_wait_present size");
#define DRM_IOCTL_LVDA_WAIT_PRESENT_V24 \
	_IOWR(LVDA_DRM_IOCTL_BASE, LVDA_DRM_COMMAND_BASE + LVDA_DRM_WAIT_PRESENT, \
	      struct lvda_wait_present_v24)

static int count_fds(void)
{
	DIR *d = opendir("/proc/self/fd");
	int n = 0;

	if (!d)
		return -1;
	while (readdir(d))
		n++;
	closedir(d);
	return n;
}

/* vgem fence ioctls (include/uapi/drm/vgem_drm.h), declared here so the
 * test does not depend on where the distro installs that header. */
struct test_vgem_fence_attach {
	uint32_t handle, flags, out_fence;
	/* cppcheck-suppress unusedStructMember */
	uint32_t pad;
};
struct test_vgem_fence_signal {
	uint32_t fence, flags;
};
#define TEST_VGEM_FENCE_WRITE 0x1
#define TEST_IOCTL_VGEM_FENCE_ATTACH \
	_IOWR('d', 0x40 + 0x1, struct test_vgem_fence_attach)
#define TEST_IOCTL_VGEM_FENCE_SIGNAL \
	_IOW('d', 0x40 + 0x2, struct test_vgem_fence_signal)

static int fd_signalled(int f)
{
	struct pollfd p = { .fd = f, .events = POLLIN };

	return poll(&p, 1, 0) == 1;
}

static int wait_present(uint64_t seq, uint32_t timeout_ms,
			struct lvda_wait_present *w)
{
	memset(w, 0, sizeof(*w));
	w->crtc_id = crtc_id;
	w->sequence = seq;
	w->timeout_ms = timeout_ms;
	return ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, w);
}

/* Source-card GEM handle of the buffer behind the last make_fb() fb. */
static uint32_t last_src_handle;

/* Dumb buffer on card `cfd` with an fb on the lvda card (via PRIME when
 * cfd is foreign). Returns the fb id and the buffer's own DMA-BUF fd. */
static uint32_t make_fb(int cfd, int *dmabuf_out)
{
	uint32_t handle, pitch, lvda_handle;
	uint64_t size;
	int dmabuf;

	if (drmModeCreateDumbBuffer(cfd, mode.hdisplay, mode.vdisplay, 32, 0,
				    &handle, &pitch, &size))
		return 0;
	last_src_handle = handle;
	if (drmPrimeHandleToFD(cfd, handle, DRM_CLOEXEC | DRM_RDWR, &dmabuf))
		return 0;
	if (cfd == fd)
		lvda_handle = handle;
	else if (drmPrimeFDToHandle(fd, dmabuf, &lvda_handle))
		return 0;

	uint32_t handles[4] = { lvda_handle }, pitches[4] = { pitch };
	uint32_t offsets[4] = { 0 }, fb = 0;

	if (drmModeAddFB2(fd, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888,
			  handles, pitches, offsets, &fb, 0))
		return 0;
	*dmabuf_out = dmabuf;
	return fb;
}

static int commit_fb(uint32_t fb, uint32_t flags)
{
	drmModeAtomicReqPtr req = drmModeAtomicAlloc();
	int ret;

	drmModeAtomicAddProperty(req, plane_id,
				 prop_id(plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID"), fb);
	ret = drmModeAtomicCommit(fd, req, flags, NULL);
	drmModeAtomicFree(req);
	return ret;
}

#define CURSOR_SIZE 64u

static uint32_t make_cursor_fb(uint32_t *handle)
{
	uint32_t pitch, fb;
	uint64_t size;

	if (drmModeCreateDumbBuffer(fd, CURSOR_SIZE, CURSOR_SIZE, 32, 0,
				    handle, &pitch, &size))
		return 0;

	uint32_t handles[4] = { *handle }, pitches[4] = { pitch };
	uint32_t offsets[4] = { 0 };

	if (drmModeAddFB2(fd, CURSOR_SIZE, CURSOR_SIZE, DRM_FORMAT_ARGB8888,
			  handles, pitches, offsets, &fb, 0)) {
		drmModeDestroyDumbBuffer(fd, *handle);
		return 0;
	}
	return fb;
}

static int commit_cursor(uint32_t plane, uint32_t fb)
{
	const struct { const char *name; uint64_t value; } props[] = {
		{ "FB_ID", fb }, { "CRTC_ID", fb ? crtc_id : 0 },
		{ "SRC_X", 0 }, { "SRC_Y", 0 },
		{ "SRC_W", CURSOR_SIZE << 16 }, { "SRC_H", CURSOR_SIZE << 16 },
		{ "CRTC_X", 0 }, { "CRTC_Y", 0 },
		{ "CRTC_W", CURSOR_SIZE }, { "CRTC_H", CURSOR_SIZE },
	};
	drmModeAtomicReqPtr req = drmModeAtomicAlloc();
	int ret = -1;

	if (!req)
		return -1;
	for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		uint32_t id = prop_id(plane, DRM_MODE_OBJECT_PLANE, props[i].name);

		if (!id || drmModeAtomicAddProperty(req, plane, id, props[i].value) < 0)
			goto out;
	}
	ret = drmModeAtomicCommit(fd, req, 0, NULL);
out:
	drmModeAtomicFree(req);
	return ret;
}

static int waiter_sleeping(pid_t pid, double deadline)
{
	char path[64], stat[256];
	const struct timespec pause = { .tv_nsec = 1000000 };

	snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
	do {
		FILE *f = fopen(path, "r");
		if (!f)
			return 0;
		const char *end = fgets(stat, sizeof(stat), f) ? strrchr(stat, ')') : NULL;
		fclose(f);
		if (end && end[1] == ' ' && end[2] == 'S')
			return 1;
		if (!end || end[2] == 'Z')
			return 0;
		nanosleep(&pause, NULL);
	} while (now_ms() < deadline);
	return 0;
}

static void check_frame_wait(const struct lvda_wait_present *prev,
			     uint32_t cursor, uint32_t fb)
{
	const uint32_t timeout = cursor ? 500 : LVDA_PRESENT_MAX_TIMEOUT_MS;
	const uint32_t outcome = cursor ? LVDA_PRESENT_TIMEOUT : LVDA_PRESENT_CHANGED;
	double deadline = now_ms() + timeout / 2;
	pid_t pid = fork();

	if (!check(pid >= 0, "start REQ_FRAME waiter"))
		return;
	if (pid == 0) {
		struct lvda_wait_present w = {
			.crtc_id = crtc_id,
			.timeout_ms = timeout,
			.sequence = prev->sequence,
			.frame_sequence = prev->frame_sequence,
			.request = LVDA_PRESENT_REQ_FRAME,
		};
		double start = now_ms();
		int ret = ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, &w);
		double elapsed = now_ms() - start;

		_exit(ret == 0 && w.flags == (outcome | LVDA_PRESENT_FRAME_SEQ) &&
		      w.sequence == prev->sequence + 1 &&
		      w.frame_sequence == prev->frame_sequence + (cursor ? 0u : 1u) &&
		      (cursor ? elapsed >= timeout - 30 : elapsed < timeout)
		      ? EXIT_SUCCESS : EXIT_FAILURE);
	}

	/* WAIT_PRESENT is the child's only blocking operation before _exit. */
	if (check(waiter_sleeping(pid, deadline), "REQ_FRAME waiter is blocked before commit"))
		check((cursor ? commit_cursor(cursor, fb) : commit_fb(fb, 0)) == 0,
		      cursor ? "commit only the cursor plane" : "flip the primary plane");

	int status;
	pid_t done;

	do {
		done = waitpid(pid, &status, 0);
	} while (done < 0 && errno == EINTR);
	check(done == pid && WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS,
	      cursor ? "REQ_FRAME times out across a cursor commit (sequence +1 only)"
		     : "REQ_FRAME wakes on a primary flip (both counters +1)");
}

static void check_frame_sequence(uint32_t cursor, uint32_t current, uint32_t next)
{
	struct lvda_wait_present prev, w;
	uint32_t handle, fb;

	if (!check(cursor != 0, "CRTC has a cursor plane"))
		return;
	fb = make_cursor_fb(&handle);
	if (!check(fb != 0, "create ARGB8888 cursor framebuffer"))
		return;
	if (!check(wait_present(0, 0, &prev) == 0, "query counters before cursor commit"))
		goto out;
	check_frame_wait(&prev, cursor, fb);
	if (!check(wait_present(prev.sequence, 0, &w) == 0,
		   "query counters after cursor commit"))
		goto out;
	check(w.flags == (LVDA_PRESENT_CHANGED | LVDA_PRESENT_FRAME_SEQ) &&
	      w.sequence == prev.sequence + 1 && w.frame_sequence == prev.frame_sequence,
	      "cursor-only commit advances only the presentation sequence");

	struct lvda_wait_present_v24 old = { .crtc_id = crtc_id, .sequence = prev.sequence };
	const uint32_t old_flags = LVDA_PRESENT_CHANGED | LVDA_PRESENT_TIMEOUT | LVDA_PRESENT_PENDING;

	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT_V24, &old) == 0 &&
	      (old.flags & old_flags) == LVDA_PRESENT_CHANGED &&
	      old.sequence == w.sequence && old.timestamp_ns == w.timestamp_ns,
	      "2.4-sized WAIT_PRESENT sees the cursor presentation");
	old = (struct lvda_wait_present_v24){ .crtc_id = crtc_id, .sequence = w.sequence };
	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT_V24, &old) == 0 &&
	      (old.flags & old_flags) == LVDA_PRESENT_TIMEOUT && old.sequence == w.sequence,
	      "2.4-sized WAIT_PRESENT reports an unchanged sequence");

	prev = w;
	if (!check(commit_fb(current, 0) == 0, "re-commit the same primary framebuffer") ||
	    !check(wait_present(prev.sequence, 0, &w) == 0,
		   "query counters after re-committing the primary framebuffer"))
		goto out;
	check(w.flags == (LVDA_PRESENT_CHANGED | LVDA_PRESENT_FRAME_SEQ) &&
	      w.sequence == prev.sequence + 1 && w.frame_sequence == prev.frame_sequence,
	      "same primary framebuffer advances only the presentation sequence");
	check_frame_wait(&w, 0, next);
out:
	check(commit_cursor(cursor, 0) == 0, "disable cursor plane");
	drmModeRmFB(fd, fb);
	drmModeDestroyDumbBuffer(fd, handle);
}

static int modeset(uint32_t fb, int on)
{
	uint32_t blob = 0;
	drmModeAtomicReqPtr req = drmModeAtomicAlloc();
	int ret;

	if (on)
		drmModeCreatePropertyBlob(fd, &mode, sizeof(mode), &blob);
	struct { uint32_t obj, type; const char *name; uint64_t val; } set[] = {
		{ conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", on ? crtc_id : 0 },
		{ crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob },
		{ crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", on },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", on ? fb : 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID", on ? crtc_id : 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X", 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W", on ? (uint64_t)mode.hdisplay << 16 : 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H", on ? (uint64_t)mode.vdisplay << 16 : 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W", on ? mode.hdisplay : 0 },
		{ plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H", on ? mode.vdisplay : 0 },
	};

	for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++)
		drmModeAtomicAddProperty(req, set[i].obj,
					 prop_id(set[i].obj, set[i].type, set[i].name),
					 set[i].val);
	ret = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
	drmModeAtomicFree(req);
	return ret;
}

static int open_foreign(unsigned int lvda_minor)
{
	for (int i = 0; i < 64; i++) {
		char path[32];
		int f;

		if ((unsigned int)i == lvda_minor)
			continue;
		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		f = open(path, O_RDWR | O_CLOEXEC);
		if (f < 0)
			continue;
		drmVersionPtr v = drmGetVersion(f);
		int lvda = v && v->name && strcmp(v->name, "lvda") == 0;

		drmFreeVersion(v);
		if (!lvda)
			return f;
		close(f);
	}
	return -1;
}

static int skip(const char *why)
{
	printf("SKIP: present_frame: %s\n", why);
	return EXIT_SUCCESS;
}

int main(void)
{
	int lvda_fd = open("/dev/lvda", O_RDWR);
	struct lvda_add add;
	struct lvda_frame fr;
	struct lvda_wait_present w;
	char card[64], msg[160];

	if (lvda_fd < 0)
		return skip("/dev/lvda absent");
	memset(&add, 0, sizeof(add));
	add.width = 1280;
	add.height = 720;
	add.refresh_mhz = 60000;
	if (ioctl(lvda_fd, LVDA_IOC_ADD, &add) < 0) {
		fprintf(stderr, "LVDA_IOC_ADD: %s\n", strerror(errno));
		return EXIT_FAILURE;
	}
	snprintf(card, sizeof(card), "/dev/dri/card%u", add.drm_card_minor);
	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return skip("cannot open DRM card");
	if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) ||
	    drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1))
		return skip("atomic caps unavailable");

	drmModeResPtr res = drmModeGetResources(fd);

	for (int i = 0; res && i < res->count_connectors && !conn_id; i++) {
		drmModeConnectorPtr c = drmModeGetConnector(fd, res->connectors[i]);

		if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes) {
			conn_id = c->connector_id;
			mode = c->modes[0];
		}
		drmModeFreeConnector(c);
	}
	if (!conn_id)
		return skip("no connected connector");
	crtc_id = res->crtcs[0];
	drmModePlaneResPtr planes = drmModeGetPlaneResources(fd);
	uint32_t cursor_id = 0;

	for (uint32_t i = 0; planes && i < planes->count_planes; i++) {
		drmModePlanePtr plane = drmModeGetPlane(fd, planes->planes[i]);

		if (plane && (plane->possible_crtcs & 1u)) {
			uint64_t type = prop_val(plane->plane_id, DRM_MODE_OBJECT_PLANE, "type");

			if (type == DRM_PLANE_TYPE_PRIMARY)
				plane_id = plane->plane_id;
			else if (type == DRM_PLANE_TYPE_CURSOR)
				cursor_id = plane->plane_id;
		}
		drmModeFreePlane(plane);
	}
	drmModeFreePlaneResources(planes);
	if (!plane_id)
		return skip("no primary plane");

	/* --- before any modeset -------------------------------------- */
	if (wait_present(0, 0, &w)) {
		if (errno == EACCES || errno == EPERM)
			return skip("CAP_SYS_ADMIN required");
		fprintf(stderr, "WAIT_PRESENT: %s\n", strerror(errno));
		return EXIT_FAILURE;
	}
	uint64_t seq0 = w.sequence;

	check(w.flags & LVDA_PRESENT_FRAME_SEQ, "query advertises FRAME_SEQ");
	check((w.flags & ~LVDA_PRESENT_FRAME_SEQ) ==
	      (seq0 ? LVDA_PRESENT_CHANGED : LVDA_PRESENT_TIMEOUT),
	      "query reports CHANGED iff the sequence differs");
	check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_EMPTY &&
	      fr.dma_buf_fds[0] == -1,
	      "GET_FRAME before modeset is EMPTY");

	/* --- input validation ---------------------------------------- */
	w = (struct lvda_wait_present){ .crtc_id = crtc_id, .request = 1u << 7 };
	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, &w) < 0 && errno == EINVAL,
	      "WAIT_PRESENT rejects unknown request bits");
	w = (struct lvda_wait_present){ .crtc_id = crtc_id, .reserved = 1 };
	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, &w) < 0 && errno == EINVAL,
	      "WAIT_PRESENT rejects nonzero tail reserved");
	memset(&w, 0, sizeof(w));
	w.crtc_id = crtc_id;
	w.timeout_ms = LVDA_PRESENT_MAX_TIMEOUT_MS + 1;
	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, &w) < 0 && errno == EINVAL,
	      "WAIT_PRESENT rejects timeout above the maximum");
	memset(&w, 0, sizeof(w));
	w.crtc_id = 0xdeadbeef;
	check(ioctl(fd, DRM_IOCTL_LVDA_WAIT_PRESENT, &w) < 0 && errno == ENOENT,
	      "WAIT_PRESENT rejects an unknown CRTC");
	memset(&fr, 0, sizeof(fr));
	fr.crtc_id = crtc_id;
	fr.reserved[3] = 1;
	check(ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME, &fr) < 0 && errno == EINVAL,
	      "GET_FRAME rejects nonzero reserved");
	memset(&fr, 0, sizeof(fr));
	fr.crtc_id = crtc_id;
	fr.request = 1u << 7;
	check(ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME, &fr) < 0 && errno == EINVAL,
	      "GET_FRAME rejects unknown request bits");
	memset(&fr, 0, sizeof(fr));
	fr.crtc_id = crtc_id;
	fr.sync_file_fds[0] = 3;
	check(ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME, &fr) < 0 && errno == EINVAL,
	      "GET_FRAME rejects nonzero sync_file_fds on input");
	memset(&fr, 0, sizeof(fr));
	fr.crtc_id = crtc_id;
	fr.reserved2[2] = 1;
	check(ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME, &fr) < 0 && errno == EINVAL,
	      "GET_FRAME rejects nonzero reserved2");

	/* --- modeset: frame exported, same buffer -------------------- */
	int dmabuf[2];
	const uint32_t fb[2] = { make_fb(fd, &dmabuf[0]), make_fb(fd, &dmabuf[1]) };

	if (!fb[0] || !fb[1])
		return skip("dumb buffers unavailable (no DRM master)");
	if (modeset(fb[0], 1)) {
		fprintf(stderr, "modeset: %s\n", strerror(errno));
		return EXIT_FAILURE;
	}
	check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_READY &&
	      fr.sequence > seq0,
	      "after modeset GET_FRAME is READY with a newer sequence");
	check(fr.width == mode.hdisplay && fr.height == mode.vdisplay &&
	      fr.fourcc == DRM_FORMAT_XRGB8888 && fr.plane_count == 1 &&
	      fr.pitches[0] >= mode.hdisplay * 4u && fr.dma_buf_fds[1] == -1,
	      "frame layout matches the framebuffer");
	check(fr.modifier == DRM_FORMAT_MOD_INVALID,
	      "fb added without modifiers reports DRM_FORMAT_MOD_INVALID");
	check(fr.dma_buf_fds[0] >= 0 &&
	      inode_of(fr.dma_buf_fds[0]) == inode_of(dmabuf[0]),
	      "exported DMA-BUF is the scanned-out buffer");
	uint64_t seq1 = fr.sequence;

	close_frame(&fr);

	/* --- 2.4: write fences on request ---------------------------- */
	check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_READY &&
	      fr.sync_file_fds[0] == -1,
	      "without a request: no SYNC_FILES flag, sync_file_fds are -1");
	close_frame(&fr);
	check(get_frame_req(&fr, LVDA_FRAME_REQ_SYNC_FILES) == 0 &&
	      fr.flags == (LVDA_FRAME_READY | LVDA_FRAME_SYNC_FILES) &&
	      fr.sync_file_fds[0] == -1 && fr.sync_file_fds[1] == -1,
	      "with a request: SYNC_FILES set, an idle buffer has no fence (-1)");
	close_frame(&fr);

	/* --- 2.4: a 2.3 binary (112-byte struct) still works ---------- */
	{
		struct lvda_frame_v23 old;
		int before = count_fds();

		memset(&old, 0, sizeof(old));
		old.crtc_id = crtc_id;
		check(ioctl(fd, DRM_IOCTL_LVDA_GET_FRAME_V23, &old) == 0 &&
		      old.flags == LVDA_FRAME_READY && old.sequence == seq1 &&
		      old.dma_buf_fds[0] >= 0 &&
		      inode_of(old.dma_buf_fds[0]) == inode_of(dmabuf[0]),
		      "2.3-sized GET_FRAME returns the frame");
		if (old.dma_buf_fds[0] >= 0)
			close(old.dma_buf_fds[0]);
		check(count_fds() == before,
		      "2.3-sized GET_FRAME leaves no extra descriptors behind");
	}

	/* --- 2.4: PENDING ---------------------------------------------- */
	check(wait_present(seq1, 0, &w) == 0 && !(w.flags & LVDA_PRESENT_PENDING),
	      "no PENDING once the blocking modeset has been presented");

	/* --- a queued flip wakes a blocked waiter -------------------- */
	check(commit_fb(fb[1], DRM_MODE_ATOMIC_NONBLOCK) == 0,
	      "nonblocking flip queued");
	check(wait_present(seq1, 0, &w) == 0, "query right after the flip");
	if (w.sequence == seq1)
		check(w.flags == (LVDA_PRESENT_TIMEOUT | LVDA_PRESENT_PENDING |
				  LVDA_PRESENT_FRAME_SEQ),
		      "the queued, unpresented flip reports PENDING");
	else
		printf("note: flip presented before the query; PENDING not observable\n");
	double t0 = now_ms();

	check(wait_present(seq1, 1000, &w) == 0 &&
	      w.flags == (LVDA_PRESENT_CHANGED | LVDA_PRESENT_FRAME_SEQ) &&
	      w.sequence == seq1 + 1,
	      "WAIT_PRESENT wakes on the flip, sequence +1");
	snprintf(msg, sizeof(msg), "woke within one refresh (%.2f ms)", now_ms() - t0);
	check(now_ms() - t0 < 40.0, msg);
	check(w.timestamp_ns > 0, "presentation timestamp set");
	check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_READY &&
	      fr.sequence == w.sequence &&
	      inode_of(fr.dma_buf_fds[0]) == inode_of(dmabuf[1]),
	      "GET_FRAME after the wake exports the flipped-to buffer");
	close_frame(&fr);

	/* --- no commits: timeout ------------------------------------- */
	t0 = now_ms();
	check(wait_present(w.sequence, 50, &w) == 0 &&
	      w.flags == (LVDA_PRESENT_TIMEOUT | LVDA_PRESENT_FRAME_SEQ),
	      "WAIT_PRESENT times out with no commits");
	snprintf(msg, sizeof(msg), "timeout honoured (%.2f ms >= 40)", now_ms() - t0);
	check(now_ms() - t0 >= 40.0, msg);

	check_frame_sequence(cursor_id, fb[1], fb[0]);

	/* --- PRIME-imported buffer exports its original DMA-BUF ------ */
	int foreign = open_foreign(add.drm_card_minor);

	if (foreign < 0) {
		printf("skip: no foreign card for the PRIME check (modprobe vgem?)\n");
	} else {
		int vdmabuf;
		uint32_t vfb = make_fb(foreign, &vdmabuf);

		check(vfb && commit_fb(vfb, 0) == 0, "flip to a vgem-imported fb");
		check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_READY &&
		      inode_of(fr.dma_buf_fds[0]) == inode_of(vdmabuf),
		      "imported fb is exported as the exporter's own DMA-BUF");
		close_frame(&fr);

		/* A writer that starts on the presented buffer shows up as a
		 * live fence that signals together with the writer's. */
		struct test_vgem_fence_attach fa = {
			.handle = last_src_handle, .flags = TEST_VGEM_FENCE_WRITE,
		};
		drmVersionPtr fv = drmGetVersion(foreign);
		int is_vgem = fv && fv->name && strcmp(fv->name, "vgem") == 0;

		drmFreeVersion(fv);
		if (!is_vgem || ioctl(foreign, TEST_IOCTL_VGEM_FENCE_ATTACH, &fa)) {
			printf("skip: fence export check needs vgem fences\n");
		} else {
			check(get_frame_req(&fr, LVDA_FRAME_REQ_SYNC_FILES) == 0 &&
			      (fr.flags & LVDA_FRAME_SYNC_FILES) &&
			      fr.sync_file_fds[0] >= 0,
			      "a pending vgem write fence is exported as a sync_file");
			int sf = fr.sync_file_fds[0];

			check(sf >= 0 && !fd_signalled(sf),
			      "the exported fence is unsignalled while vgem writes");
			struct test_vgem_fence_signal fs = { .fence = fa.out_fence };

			check(ioctl(foreign, TEST_IOCTL_VGEM_FENCE_SIGNAL, &fs) == 0,
			      "vgem fence signalled");
			check(sf >= 0 && fd_signalled(sf),
			      "the exported fence signals with the vgem fence");
			close_frame(&fr);
			check(get_frame_req(&fr, LVDA_FRAME_REQ_SYNC_FILES) == 0 &&
			      fr.sync_file_fds[0] == -1,
			      "no fence once the writer is done");
			close_frame(&fr);
		}
	}

	/* --- CRTC off: EMPTY ----------------------------------------- */
	check(modeset(0, 0) == 0, "CRTC disabled");
	check(get_frame(&fr) == 0 && fr.flags == LVDA_FRAME_EMPTY,
	      "GET_FRAME with the CRTC off is EMPTY");

	printf("%s: present_frame (%d failure(s))\n",
	       failures ? "FAIL" : "PASS", failures);
	close(fd);
	close(lvda_fd);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
