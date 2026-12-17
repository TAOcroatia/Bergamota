/*
 * SPDX-License-Identifier: MIT
 *
 * libdrm stand-in for Mesa's freedreno "msm" backend on Heartwood (Poco F1, Adreno 630).
 *
 * Mesa's src/freedreno/drm/msm backend talks to /dev/dri/renderD* through libdrm (drmCommandWriteRead,
 * drmIoctl, drmGetVersion) and mmap()s buffers at the offset GEM_INFO(GET_OFFSET) returns. On Heartwood the
 * same requests are selectors of the IOKit user client "SweetAdreno630" (xnu/gpu-abi/sweet_adreno_abi.h,
 * docs/GPU_KERNEL.md), so this file provides, under the libdrm names, exactly what the backend calls and
 * forwards each request to IOConnectCallStructMethod. No Mesa source change is needed:
 *
 *   - "device fds" are dups of /dev/null (so os_dupfd_cloexec, close and fstat keep working); every such
 *     fd means THE connection (one GPU, one connection per process);
 *   - mmap()/munmap() of such an fd are interposed (dyld __interpose) and turned into
 *     IOConnectMapMemory64 / IOConnectUnmapMemory64 with the BO handle as memoryType (msm "offset" = handle);
 *   - absolute CLOCK_MONOTONIC timeouts of WAIT_FENCE / GEM_CPU_PREP become relative ones (the kernel ABI);
 *   - the reported DRM version is msm 1.3: no softpin, no robustness params, relocations + kernel-assigned
 *     iovas (GET_IOVA), submit queues, GMEM_BASE. Newer versions would make Mesa assign GPU addresses itself.
 *
 * Build: gpu/freedreno-sweet/build.sh (arm64e dylib, install name libdrm.2.dylib so a Mesa linked against a
 * libdrm of the same name uses it; also libdrm_freedreno-free: Mesa's freedreno does not use libdrm_freedreno).
 * Turnip (Vulkan) also runs over it: syncobjs are emulated on the kernel's fences and drmGetDevices2 names one device (below).
 * Mesa configuration: gpu/freedreno-sweet/README.md.
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "../../xnu/gpu-abi/sweet_adreno_abi.h"

#define EXPORT __attribute__((visibility("default")))
#define DRM_COMMAND_BASE 0x40
#define DRM_IOCTL_GEM_CLOSE_NR 0x09

typedef struct _drmVersion {
	int   version_major, version_minor, version_patchlevel;
	int   name_len;
	char *name;
	int   date_len;
	char *date;
	int   desc_len;
	char *desc;
} drmVersion, *drmVersionPtr;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t g_conn;
static dev_t g_null_rdev;
static int g_trace;
static int g_bc_enabled = 1;      /* SWEET_NO_BO_CACHE turns the GEM handle cache off (diagnostic) */

/*
 * Buffer log (Chlorophyll, GPU fault hunting): when /private/var/tmp/drm-bolog exists at connect time, every BO this
 * process creates, imports, gets a GPU address for and closes, and every submit (its fence and BO handles), is appended
 * to /private/var/tmp/drmlog/<process>-<pid>.log, one line each, microseconds since boot first:
 *   T new h=H size=S | T sbo h=H surf=ID size=S iova=A | T iova h=H A | T close h=H | T submit fence=F bos=H,H,...
 * A kernel SMMU fault prints the faulting GPU address (FAR) and the last submitted fence: the log names the BO that
 * covered that address, when it was closed and which submit used it. The file starts over at 32 MiB (the old one is .old).
 */
static int g_bolog = -1;
static int g_bolog_fd = -1;
static char g_bolog_path[160];
static pthread_mutex_t g_bolog_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_bo_new, g_bo_close;   /* successful GEM_NEW / GEM_CLOSE calls (diagnostic live BO count) */

static void
bolog_open(void)
{
	struct stat st;

	g_bolog = stat("/private/var/tmp/drm-bolog", &st) == 0;
	if (!g_bolog) {
		return;
	}
	char name[64];
	const char *pn = getprogname();
	snprintf(name, sizeof(name), "%s", pn ? pn : "proc");
	mkdir("/private/var/tmp/drmlog", 0777);
	snprintf(g_bolog_path, sizeof(g_bolog_path), "/private/var/tmp/drmlog/%s-%d.log", name, (int)getpid());
	g_bolog_fd = open(g_bolog_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (g_bolog_fd < 0) {
		g_bolog = 0;
	}
}

/* The switch is read at connect time, but a long-lived process (backboardd) connects before the file can be created:
 * look again at most once a second while it is off, as bg_trace() does for the Metal shim's trace. */
static void
bolog_poll(void)
{
	static time_t next;

	if (g_bolog > 0) {
		return;
	}
	time_t now = time(NULL);
	if (now < next) {
		return;
	}
	next = now + 1;
	bolog_open();
}

static void
bolog_line(const char *line, size_t n)
{
	struct stat st;

	pthread_mutex_lock(&g_bolog_lock);
	if (g_bolog_fd >= 0 && fstat(g_bolog_fd, &st) == 0 && st.st_size > (32 << 20)) {
		char old[176];
		snprintf(old, sizeof(old), "%s.old", g_bolog_path);
		rename(g_bolog_path, old);
		close(g_bolog_fd);
		g_bolog_fd = open(g_bolog_path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
	}
	if (g_bolog_fd >= 0) {
		(void)write(g_bolog_fd, line, n);
	}
	pthread_mutex_unlock(&g_bolog_lock);
}

static unsigned long long
bolog_us(void)
{
	return (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000ull);
}

/*
 * Leak attribution. With /private/var/tmp/drm-bolog present and TU_DEBUG=bos in /private/var/tmp/bgmtl-bb.env, Turnip names
 * every BO it allocates (tu_bo_set_kernel_name -> GEM_INFO SET_NAME: a command stream BO carries its stream's name, a
 * vkAllocateMemory BO "vkAllocateMemory(<n>kb)"). The kernel accepts the name and throws it away; here the live set is kept
 * per handle and, every 20 s, what it is made of (and how much it grew since the previous report) is written to the log. A
 * BO that is never closed then names the allocator that made it instead of leaving a bare size behind.
 */
#define LEAK_SLOTS 8192
/* <mach/mach.h> does not promise this one (it is declared in <mach/vm_map.h>); spelled out here so the shim builds with
 * any SDK that keeps it to itself. The name a Turnip BO carries is a string in this same address space: copy it with the
 * kernel's own byte mover so a stale pointer cannot fault the process. */
extern kern_return_t vm_read_overwrite(vm_map_t task, vm_address_t address, vm_size_t size, vm_address_t data, vm_size_t *out);
static struct leak_ent {
	uint32_t handle;
	uint32_t size;
	char name[24];
} g_leak[LEAK_SLOTS];
static unsigned g_leak_names, g_leak_namelines;   /* SET_NAME calls seen / name lines written */
static pthread_mutex_t g_leak_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char name[24]; unsigned live; unsigned long long bytes; } g_leak_prev[64];
static unsigned g_leak_prev_n;
static pthread_t g_leak_thread;
static int g_leak_running;

static void
leak_new(uint32_t handle, unsigned long long size)
{
	struct leak_ent *e;

	if (handle == 0) {
		return;
	}
	e = &g_leak[(size_t)handle & (LEAK_SLOTS - 1)];   /* handles are small and dense: a collision only drops an older entry */
	e->handle = handle;
	e->size = (uint32_t)size;
	e->name[0] = 0;
}

static struct leak_ent *
leak_find(uint32_t handle)
{
	struct leak_ent *e = &g_leak[(size_t)handle & (LEAK_SLOTS - 1)];

	return e->handle == handle ? e : NULL;
}

static void
leak_close(uint32_t handle)
{
	struct leak_ent *e = leak_find(handle);

	if (e != NULL) {
		e->handle = 0;
		e->size = 0;
		e->name[0] = 0;
	}
}

static void
leak_name(uint32_t handle, const char *name)
{
	struct leak_ent *e = leak_find(handle);

	g_leak_names++;
	if (e == NULL || name == NULL || name[0] == 0) {
		return;
	}
	strlcpy(e->name, name, sizeof(e->name));
}

static void
leak_report(void)
{
	char b[1000];
	int n;
	unsigned live = 0, i, k, nb = 0;
	unsigned long long bytes = 0, big[4] = { 0 };
	struct { char name[24]; unsigned live; unsigned long long bytes; } cur[64];

	memset(cur, 0, sizeof(cur));
	pthread_mutex_lock(&g_leak_lock);
	for (i = 0; i < LEAK_SLOTS; i++) {
		struct leak_ent *e = &g_leak[i];
		const char *nm;
		if (e->handle == 0) {
			continue;
		}
		nm = e->name[0] ? e->name : "(unnamed)";
		live++;
		bytes += e->size;
		for (k = 0; k < nb; k++) {
			if (strcmp(cur[k].name, nm) == 0) {
				break;
			}
		}
		if (k == nb && nb < 64) {
			strlcpy(cur[nb].name, nm, sizeof(cur[nb].name));
			nb++;
		}
		if (k < nb) {
			cur[k].live++;
			cur[k].bytes += e->size;
		}
		if (e->size > big[0]) {
			big[3] = big[2]; big[2] = big[1]; big[1] = big[0]; big[0] = e->size;
		} else if (e->size > big[1]) {
			big[3] = big[2]; big[2] = big[1]; big[1] = e->size;
		} else if (e->size > big[2]) {
			big[3] = big[2]; big[2] = e->size;
		} else if (e->size > big[3]) {
			big[3] = e->size;
		}
	}
	/* most numerous first: the line is truncated at 1000 characters, and the biggest bucket names the allocator */
	for (i = 1; i < nb; i++) {
		for (k = i; k > 0 && cur[k].live > cur[k - 1].live; k--) {
			char tn[24];
			unsigned tl = cur[k].live;
			unsigned long long tb = cur[k].bytes;
			memcpy(tn, cur[k].name, sizeof(tn));
			memcpy(cur[k].name, cur[k - 1].name, sizeof(tn));
			cur[k].live = cur[k - 1].live;
			cur[k].bytes = cur[k - 1].bytes;
			memcpy(cur[k - 1].name, tn, sizeof(tn));
			cur[k - 1].live = tl;
			cur[k - 1].bytes = tb;
		}
	}
	pthread_mutex_unlock(&g_leak_lock);

	n = snprintf(b, sizeof(b), "%llu leak live=%u bytes=%llu names=%u big=%llu,%llu,%llu", bolog_us(), live, bytes, g_leak_names,
	    big[0], big[1], big[2]);
	for (i = 0; i < nb && n > 0 && n < (int)sizeof(b) - 60; i++) {
		unsigned was_live = 0;
		for (k = 0; k < g_leak_prev_n; k++) {
			if (strcmp(g_leak_prev[k].name, cur[i].name) == 0) {
				was_live = g_leak_prev[k].live;
				break;
			}
		}
		if (cur[i].live == 0) {
			continue;
		}
		n += snprintf(b + n, sizeof(b) - (size_t)n, " %s%s:%u/%llu", cur[i].live > was_live ? "+" : "", cur[i].name, cur[i].live,
		    cur[i].bytes);
	}
	if (n > 0 && n < (int)sizeof(b) - 1) {
		b[n++] = '\n';
		bolog_line(b, (size_t)n);
	}
	g_leak_prev_n = nb < 64 ? nb : 64;
	memcpy(g_leak_prev, cur, g_leak_prev_n * sizeof(g_leak_prev[0]));
}

static void *
leak_reporter(void *arg)
{
	(void)arg;
	for (;;) {
		sleep(20);
		if (g_bolog > 0) {
			leak_report();
		}
	}
	return NULL;
}

/* after a successful call: in = what was sent, out = what came back */
static void
bolog_call(uint32_t sel, const uint8_t *in, const uint8_t *out, size_t outsz)
{
	char b[4096];
	int n = 0;

	switch (sel) {
	case SWEET_GPU_SEL_GEM_NEW: {
		const struct sweet_msm_gem_new *i = (const void *)in, *o = (const void *)out;
		unsigned live = __atomic_load_n(&g_bo_new, __ATOMIC_RELAXED) - __atomic_load_n(&g_bo_close, __ATOMIC_RELAXED);
		n = snprintf(b, sizeof(b), "%llu new h=%u size=%llu live=%d\n", bolog_us(), outsz >= sizeof(*o) ? o->handle : 0,
		    (unsigned long long)i->size, (int)live);
		break;
	}
	case SWEET_GPU_SEL_SURFACE_BO: {
		const struct sweet_gpu_surface_bo *o = (const void *)out;
		if (outsz < sizeof(o->iova) + 16 || o->handle == 0) {
			return;
		}
		n = snprintf(b, sizeof(b), "%llu sbo h=%u surf=%u size=%llu iova=0x%llx w=%u h=%u bpr=%u off=%u fmt=0x%x planes=%u\n",
		    bolog_us(), o->handle, o->surface_id, (unsigned long long)o->size, (unsigned long long)o->iova, o->width, o->height,
		    o->bytes_per_row, o->offset, o->pixel_format, o->planes);
		break;
	}
	case SWEET_GPU_SEL_GEM_INFO: {
		const struct sweet_msm_gem_info *i = (const void *)in, *o = (const void *)out;
		if (i->info == SWEET_MSM_INFO_SET_NAME) {
			/* Turnip's TU_DEBUG=bos names every BO it allocates (tu_bo_set_kernel_name); the kernel accepts and
			 * ignores the name, but it arrives here with the string in this address space: keep it for leak_report,
			 * and log the first few (the report carries the rest). */
			char name[64] = { 0 };
			vm_size_t got = 0;
			if (i->value != 0) {
				/* not the string's fault if the pointer is stale: ask the kernel to copy, do not dereference */
				(void)vm_read_overwrite(mach_task_self(), (vm_address_t)i->value, sizeof(name) - 1, (vm_address_t)name, &got);
			}
			name[sizeof(name) - 1] = 0;
			for (char *c = name; *c; c++) {
				if (*c == '\n' || *c == '\r') {
					*c = ' ';
				}
			}
			pthread_mutex_lock(&g_leak_lock);
			leak_name(i->handle, name);
			pthread_mutex_unlock(&g_leak_lock);
			if (g_leak_namelines++ < 200) {
				n = snprintf(b, sizeof(b), "%llu name h=%u %s\n", bolog_us(), i->handle, name);
				break;
			}
			return;
		}
		if (i->info != SWEET_MSM_INFO_GET_IOVA || outsz < sizeof(*o)) {
			return;
		}
		n = snprintf(b, sizeof(b), "%llu iova h=%u 0x%llx\n", bolog_us(), i->handle, (unsigned long long)o->value);
		break;
	}
	case SWEET_GPU_SEL_GEM_CLOSE: {
		const struct sweet_gem_close *i = (const void *)in;
		n = snprintf(b, sizeof(b), "%llu close h=%u\n", bolog_us(), i->handle);
		break;
	}
	case SWEET_GPU_SEL_GEM_SUBMIT: {
		const struct sweet_msm_gem_submit *i = (const void *)in, *o = (const void *)out;
		const struct sweet_msm_gem_submit_bo *bos = (const void *)(uintptr_t)i->bos;
		n = snprintf(b, sizeof(b), "%llu submit fence=%u bos=", bolog_us(), outsz >= 8 ? o->fence : 0);
		for (uint32_t k = 0; k < i->nr_bos && n < (int)sizeof(b) - 16; k++) {
			n += snprintf(b + n, sizeof(b) - (size_t)n, k ? ",%u" : "%u", bos[k].handle);
		}
		if (n < (int)sizeof(b) - 1) {
			b[n++] = '\n';
		}
		break;
	}
	default:
		return;
	}
	if (n > 0) {
		bolog_line(b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b)));
	}
}

static int io_errno(kern_return_t kr);

/* After a failed call. A failed SURFACE_BO is otherwise invisible here (bolog_call only runs for successes), and its
 * kernel answer says why: NotFound = the surface id is not in the kernel's table, Unsupported = no memory or client
 * (pinned) memory, NoMemory/NoSpace = no GPU address space or GEM slot. */
static void
bolog_fail(uint32_t sel, const uint8_t *in, kern_return_t kr)
{
	char b[200];
	int n = 0;

	if (sel == SWEET_GPU_SEL_SURFACE_BO) {
		const struct sweet_gpu_surface_bo *i = (const void *)in;
		n = snprintf(b, sizeof(b), "%llu sbo FAIL surf=%u handle=%u kr=%#x\n", bolog_us(), i->surface_id, i->handle,
		    (unsigned)kr);
	} else if (sel == SWEET_GPU_SEL_GEM_NEW) {
		const struct sweet_msm_gem_new *i = (const void *)in;
		unsigned live = __atomic_load_n(&g_bo_new, __ATOMIC_RELAXED) - __atomic_load_n(&g_bo_close, __ATOMIC_RELAXED);
		n = snprintf(b, sizeof(b), "%llu new FAIL size=%llu kr=%#x errno=%d live=%d\n", bolog_us(),
		    (unsigned long long)i->size, (unsigned)kr, io_errno(kr), (int)live);
	} else if (sel == SWEET_GPU_SEL_GEM_CLOSE) {
		const struct sweet_gem_close *i = (const void *)in;
		n = snprintf(b, sizeof(b), "%llu close FAIL h=%u kr=%#x\n", bolog_us(), i->handle, (unsigned)kr);
	} else if (g_trace) {
		n = snprintf(b, sizeof(b), "%llu sel=%#x FAIL kr=%#x\n", bolog_us(), sel, (unsigned)kr);
	}
	if (n > 0) {
		bolog_line(b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b)));
	}
}

static struct {
	void    *addr;
	uint32_t handle;
	size_t   len;
} g_maps[16384];
static unsigned g_nmaps;

static int
io_errno(kern_return_t kr)
{
	switch (kr) {
	case kIOReturnSuccess: return 0;
	case kIOReturnNoMemory: case kIOReturnNoSpace: case kIOReturnNoResources: return ENOMEM;
	case kIOReturnBadArgument: return EINVAL;
	case kIOReturnTimeout: return ETIMEDOUT;
	case kIOReturnBusy: return EBUSY;
	case kIOReturnNotReady: case kIOReturnNotFound: return ENODEV;
	case kIOReturnUnsupported: return ENOSYS;
	case kIOReturnNotPermitted: return EPERM;
	default: return EIO;
	}
}

static int
connect_once(void)
{
	int ok = 0;

	pthread_mutex_lock(&g_lock);
	if (g_conn == IO_OBJECT_NULL) {
		struct stat st;
		if (stat("/dev/null", &st) == 0) {
			g_null_rdev = st.st_rdev;
		}
		g_trace = getenv("SWEET_DRM_TRACE") != NULL;
		g_bc_enabled = getenv("SWEET_NO_BO_CACHE") == NULL;
		bolog_open();
		if (g_bolog > 0 && !g_leak_running) {
			g_leak_running = pthread_create(&g_leak_thread, NULL, leak_reporter, NULL) == 0;
		}
		io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(SWEET_GPU_SERVICE_NAME));
		if (svc != IO_OBJECT_NULL) {
			if (IOServiceOpen(svc, mach_task_self(), 0, &g_conn) != KERN_SUCCESS) {
				g_conn = IO_OBJECT_NULL;
			}
			IOObjectRelease(svc);
		}
	}
	ok = g_conn != IO_OBJECT_NULL;
	pthread_mutex_unlock(&g_lock);
	return ok;
}

static int
is_ours(int fd)
{
	struct stat st;

	if (g_conn == IO_OBJECT_NULL || fd < 0 || fstat(fd, &st) != 0) {
		return 0;
	}
	return S_ISCHR(st.st_mode) && st.st_rdev == g_null_rdev;
}

static size_t g_sbo_size = SWEET_GPU_SURFACE_BO_V1_SIZE;   /* minor 0 layout until INFO says abi_minor >= 1 */

/* Sizes of the kernel structures (what the user client requires at least). */
static size_t
sel_size(uint32_t sel)
{
	switch (sel) {
	case SWEET_GPU_SEL_GEM_CLOSE: return sizeof(struct sweet_gem_close);
	case SWEET_GPU_SEL_GET_PARAM: return sizeof(struct sweet_msm_param);
	case SWEET_GPU_SEL_GEM_NEW: return sizeof(struct sweet_msm_gem_new);
	case SWEET_GPU_SEL_GEM_INFO: return sizeof(struct sweet_msm_gem_info);
	case SWEET_GPU_SEL_GEM_CPU_PREP: return sizeof(struct sweet_msm_gem_cpu_prep);
	case SWEET_GPU_SEL_GEM_CPU_FINI: return sizeof(struct sweet_msm_gem_cpu_fini);
	case SWEET_GPU_SEL_GEM_SUBMIT: return sizeof(struct sweet_msm_gem_submit);
	case SWEET_GPU_SEL_WAIT_FENCE: return sizeof(struct sweet_msm_wait_fence);
	case SWEET_GPU_SEL_GEM_MADVISE: return sizeof(struct sweet_msm_gem_madvise);
	case SWEET_GPU_SEL_SUBMITQUEUE_NEW: return sizeof(struct sweet_msm_submitqueue);
	case SWEET_GPU_SEL_SUBMITQUEUE_CLOSE: return sizeof(uint32_t);
	case SWEET_GPU_SEL_INFO: return sizeof(struct sweet_gpu_info);
	case SWEET_GPU_SEL_SURFACE_BO: return g_sbo_size;
	case SWEET_GPU_SEL_BO_SYNC: return sizeof(struct sweet_gpu_bo_sync);
	default: return 0;
	}
}

static int64_t
abs_to_rel_ns(const struct sweet_msm_timespec *t)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t d = (t->tv_sec - now.tv_sec) * 1000000000ll + (t->tv_nsec - now.tv_nsec);
	return d < 0 ? 0 : d;
}

static void
rel_timeout(struct sweet_msm_timespec *t)
{
	int64_t ns = abs_to_rel_ns(t);
	t->tv_sec = ns / 1000000000ll;
	t->tv_nsec = ns % 1000000000ll;
}

/* The last failed WAIT_FENCE, for whoever reports the failure (Chlorophyll's "fence timeout" also covers a fence the kernel
 * refuses as never submitted, and a GPU that is not ready): what the kernel said, and how long the call really took. */
static char g_wait_err[192];
static unsigned g_wait_err_n;

static void
wait_failed(const struct sweet_msm_wait_fence *w, kern_return_t kr, const struct timespec *t0)
{
	struct timespec t1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	int64_t took = (t1.tv_sec - t0->tv_sec) * 1000000000ll + (t1.tv_nsec - t0->tv_nsec);
	int64_t asked = w->timeout.tv_sec * 1000000000ll + w->timeout.tv_nsec;
	struct sweet_gpu_info info;
	size_t outsz = sizeof(info);
	memset(&info, 0, sizeof(info));
	kern_return_t ki = IOConnectCallStructMethod(g_conn, SWEET_GPU_SEL_INFO, NULL, 0, &info, &outsz);
	snprintf(g_wait_err, sizeof(g_wait_err), "WAIT_FENCE #%u fence %u queue %u: kr %#x (errno %d) after %lld of %lld ms; info kr %#x flags %#x last submitted %u",
	    ++g_wait_err_n, w->fence, w->queueid, kr, io_errno(kr), (long long)(took / 1000000), (long long)(asked / 1000000), ki, info.flags, info.last_fence);
}

/* Chlorophyll takes this when a fence wait fails: copies the last WAIT_FENCE failure into buf and forgets it, so an
 * empty answer means the wait failed without a WAIT_FENCE failing (Mesa's own wait for its submit thread). */
EXPORT void
sweet_drm_take_wait_error(char *buf, size_t size)
{
	if (size == 0) {
		return;
	}
	snprintf(buf, size, "%s", g_wait_err);
	g_wait_err[0] = 0;
}

static int64_t mono_ns(void);

/* ---- Userspace GEM handle cache ---- */
/* The kernel's GEM_NEW allocates and zeroes every BO page and maps each page into the GPU address space; GEM_CLOSE unmaps
 * and frees them. For a 4-6 MB texture (the compositor's changing layer shapes) each is ~10 ms, and it runs on the display
 * thread for create and on the completion/release thread for destroy. Keep closed GEM_NEW handles open and hand them back
 * for a request that fits (best fit, bounded by bytes and entries); only handles issued by GEM_NEW (1..GEM_MAX) enter the
 * cache, so surface/prime BOs still go straight to the kernel. The kernel BO keeps its IOVA and mapping; GET_IOVA is
 * answered from the cached IOVA so a reuse costs no IOCTL at all. */
#define BO_CACHE_HANDLES   4097u       /* kernel handles are slot+1 in 1..4096 */
#define BO_CACHE_MAX_FREE  512u
#define BO_CACHE_MAX_BYTES (128ull << 20)
struct bo_live {
	uint32_t flags;
	uint32_t last_fence;           /* last submitted fence that used this BO (0 = never submitted) */
	uint8_t in_use;
	uint8_t has_iova;
	uint32_t in_submit;            /* submissions using this BO in flight in sweet_submit */
	uint64_t size;                 /* requested size rounded to 4 KiB (a lower bound on the kernel's page size) */
	uint64_t iova;
};
struct bo_free {
	uint32_t handle;
	uint32_t flags;
	uint32_t last_fence;
	uint64_t size;
	uint64_t iova;
	uint64_t seq;
	uint8_t has_iova;
};
static pthread_mutex_t g_bc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct bo_live g_bc_live[BO_CACHE_HANDLES];
static struct bo_free g_bc_free[BO_CACHE_MAX_FREE];
static unsigned g_bc_free_n;
static uint64_t g_bc_free_bytes, g_bc_seq;
static uint32_t g_bc_done_fence;       /* highest fence a WAIT_FENCE has confirmed complete; the ring is in order */
static uint64_t g_bc_new_ns, g_bc_new_max, g_bc_close_ns, g_bc_close_max;
static unsigned long g_bc_new_n, g_bc_close_n, g_bc_hit_n, g_bc_cached_n;

static int
fence_after(uint32_t a, uint32_t b)
{
	return (int32_t)(a - b) > 0;
}

/* called with g_bc_lock held */
static int
fence_done_locked(uint32_t fence)
{
	return fence == 0 || !fence_after(fence, g_bc_done_fence);
}

static void
bo_cache_note_done(uint32_t fence)
{
	if (fence == 0) {
		return;
	}
	pthread_mutex_lock(&g_bc_lock);
	if (fence_after(fence, g_bc_done_fence)) {
		g_bc_done_fence = fence;
	}
	pthread_mutex_unlock(&g_bc_lock);
}

/* One non-blocking WAIT_FENCE poll, used only when a cached BO's last fence is not known done yet. */
static int
bo_fence_probe(uint32_t fence)
{
	struct sweet_msm_wait_fence w;
	uint8_t out[64];
	size_t outsz = sizeof(out);

	memset(&w, 0, sizeof(w));
	w.fence = fence;
	w.queueid = 0;
	if (IOConnectCallStructMethod(g_conn, SWEET_GPU_SEL_WAIT_FENCE, &w, sizeof(w), out, &outsz) != KERN_SUCCESS) {
		return 0;
	}
	bo_cache_note_done(fence);
	return 1;
}

static int
bo_cache_take(uint64_t size, uint32_t flags, uint32_t *handle)
{
	if (size == 0) {
		return 0;              /* let the kernel refuse it */
	}
	uint64_t need = (size + 4095ull) & ~4095ull;
	uint32_t ro = flags & SWEET_MSM_BO_GPU_READONLY;
	int probed = 0;

	pthread_mutex_lock(&g_bc_lock);
	for (;;) {
		int best = -1, probe = -1;
		for (unsigned i = 0; i < g_bc_free_n; i++) {
			struct bo_free *e = &g_bc_free[i];
			if (e->size < need) {
				continue;
			}
			/* the kernel mapped those pages read-only (or writable): a read-only BO cannot serve a writable request */
			if ((e->flags & SWEET_MSM_BO_GPU_READONLY) && !ro) {
				continue;
			}
			if (!fence_done_locked(e->last_fence)) {
				if (probe < 0 || fence_after(g_bc_free[probe].last_fence, e->last_fence)) {
					probe = (int)i;
				}
				continue;
			}
			if (best < 0 || e->size < g_bc_free[best].size ||
			    (e->size == g_bc_free[best].size && e->seq < g_bc_free[best].seq)) {
				best = (int)i;
			}
		}
		if (best >= 0) {
			struct bo_free e = g_bc_free[best];
			g_bc_free[best] = g_bc_free[--g_bc_free_n];
			g_bc_free_bytes -= e.size;
			if (e.handle > 0 && e.handle < BO_CACHE_HANDLES && !g_bc_live[e.handle].in_use) {
				struct bo_live *l = &g_bc_live[e.handle];
				memset(l, 0, sizeof(*l));
				l->flags = e.flags;
				l->in_use = 1;
				l->size = e.size;
				l->iova = e.iova;
				l->has_iova = e.has_iova;
				__atomic_add_fetch(&g_bc_hit_n, 1, __ATOMIC_RELAXED);
				pthread_mutex_unlock(&g_bc_lock);
				*handle = e.handle;
				return 1;
			}
			continue;
		}
		if (probe < 0 || probed) {
			pthread_mutex_unlock(&g_bc_lock);
			return 0;
		}
		uint32_t f = g_bc_free[probe].last_fence;
		probed = 1;
		pthread_mutex_unlock(&g_bc_lock);
		/* A BO whose fence is still pending may become reusable while we look: poll it once instead of waiting here. */
		if (!bo_fence_probe(f)) {
			return 0;
		}
		pthread_mutex_lock(&g_bc_lock);
	}
}

static void
bo_cache_note_new(uint32_t handle, uint64_t size, uint32_t flags)
{
	if (handle == 0 || handle >= BO_CACHE_HANDLES) {
		return;
	}
	uint64_t actual = (size + 4095ull) & ~4095ull;
	pthread_mutex_lock(&g_bc_lock);
	struct bo_live *l = &g_bc_live[handle];
	memset(l, 0, sizeof(*l));
	l->flags = flags;
	l->in_use = 1;
	l->size = actual;
	pthread_mutex_unlock(&g_bc_lock);
}

static int
bo_cache_get_iova(uint32_t handle, uint64_t *iova)
{
	int ok = 0;
	if (handle > 0 && handle < BO_CACHE_HANDLES) {
		pthread_mutex_lock(&g_bc_lock);
		struct bo_live *l = &g_bc_live[handle];
		if (l->in_use && l->has_iova) {
			*iova = l->iova;
			ok = 1;
		}
		pthread_mutex_unlock(&g_bc_lock);
	}
	return ok;
}

static void
bo_cache_note_iova(uint32_t handle, uint64_t iova)
{
	if (handle == 0 || handle >= BO_CACHE_HANDLES) {
		return;
	}
	pthread_mutex_lock(&g_bc_lock);
	struct bo_live *l = &g_bc_live[handle];
	if (l->in_use && !l->has_iova) {
		l->iova = iova;
		l->has_iova = 1;
	}
	pthread_mutex_unlock(&g_bc_lock);
}

/* Called for a GEM_CLOSE of handle: returns 1 when the handle went into the cache (no kernel call), 0 to forward the
 * close to the kernel (not a GEM_NEW BO, or too large for the cache). evict[] receives up to BO_CACHE_MAX_FREE old free
 * handles whose kernel closes must run after the lock is dropped. */
static int
bo_cache_close(uint32_t handle, uint32_t *evict, unsigned *nev)
{
	*nev = 0;
	if (handle == 0 || handle >= BO_CACHE_HANDLES) {
		return 0;
	}
	pthread_mutex_lock(&g_bc_lock);
	struct bo_live *l = &g_bc_live[handle];
	if (!l->in_use) {
		pthread_mutex_unlock(&g_bc_lock);
		return 0;
	}
	/* A close racing a submit cannot know its fence yet: let the kernel's close wait for it. */
	if (l->in_submit != 0) {
		memset(l, 0, sizeof(*l));
		pthread_mutex_unlock(&g_bc_lock);
		return 0;
	}
	struct bo_free e = {
		.handle = handle,
		.flags = l->flags,
		.last_fence = l->last_fence,
		.size = l->size,
		.iova = l->iova,
		.seq = ++g_bc_seq,
		.has_iova = l->has_iova,
	};
	memset(l, 0, sizeof(*l));
	if (e.size > BO_CACHE_MAX_BYTES) {
		pthread_mutex_unlock(&g_bc_lock);
		return 0;
	}
	while ((g_bc_free_bytes + e.size > BO_CACHE_MAX_BYTES || g_bc_free_n >= BO_CACHE_MAX_FREE) && g_bc_free_n > 0) {
		unsigned victim = 0;
		for (unsigned i = 1; i < g_bc_free_n; i++) {
			if (g_bc_free[i].seq < g_bc_free[victim].seq) {
				victim = i;
			}
		}
		struct bo_free v = g_bc_free[victim];
		g_bc_free[victim] = g_bc_free[--g_bc_free_n];
		g_bc_free_bytes -= v.size;
		evict[(*nev)++] = v.handle;
	}
	g_bc_free[g_bc_free_n++] = e;
	g_bc_free_bytes += e.size;
	__atomic_add_fetch(&g_bc_cached_n, 1, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&g_bc_lock);
	return 1;
}

static void
bo_cache_kernel_close(uint32_t handle)
{
	struct sweet_gem_close a = { .handle = handle };
	uint8_t out[64];
	size_t outsz = sizeof(out);

	if (IOConnectCallStructMethod(g_conn, SWEET_GPU_SEL_GEM_CLOSE, &a, sizeof(a), out, &outsz) == KERN_SUCCESS) {
		__atomic_add_fetch(&g_bo_close, 1, __ATOMIC_RELAXED);
		if (g_bolog > 0) {
			pthread_mutex_lock(&g_leak_lock);
			leak_close(handle);
			pthread_mutex_unlock(&g_leak_lock);
		}
	}
}

/* One request: returns 0 or -errno. */
static int
sweet_call(uint32_t sel, void *data, size_t size)
{
	uint8_t in[256], out[256];
	size_t want = sel_size(sel), outsz = sizeof(out);

	if (!connect_once()) {
		return -ENODEV;
	}
	bolog_poll();
	if (want == 0 || want > sizeof(in)) {
		return -ENOSYS;
	}
	if (g_bc_enabled && sel == SWEET_GPU_SEL_GEM_NEW && data && size >= want) {
		struct sweet_msm_gem_new *g = data;
		uint32_t h = 0;
		if (bo_cache_take(g->size, g->flags, &h)) {
			g->handle = h;
			__atomic_add_fetch(&g_bo_new, 1, __ATOMIC_RELAXED);
			if (g_bolog > 0) {
				pthread_mutex_lock(&g_leak_lock);
				leak_new(h, g->size);
				pthread_mutex_unlock(&g_leak_lock);
			}
			return 0;
		}
	}
	if (g_bc_enabled && sel == SWEET_GPU_SEL_GEM_INFO && data && size >= want) {
		struct sweet_msm_gem_info *gi = data;
		uint64_t iova;
		if (gi->info == SWEET_MSM_INFO_GET_IOVA && bo_cache_get_iova(gi->handle, &iova)) {
			gi->value = iova;
			return 0;
		}
	}
	if (g_bc_enabled && sel == SWEET_GPU_SEL_GEM_CLOSE && data && size >= want) {
		struct sweet_gem_close *c = data;
		uint32_t evict[BO_CACHE_MAX_FREE];
		unsigned nev = 0;
		if (bo_cache_close(c->handle, evict, &nev)) {
			for (unsigned i = 0; i < nev; i++) {
				bo_cache_kernel_close(evict[i]);
			}
			__atomic_add_fetch(&g_bo_close, 1, __ATOMIC_RELAXED);
			if (g_bolog > 0) {
				pthread_mutex_lock(&g_leak_lock);
				leak_close(c->handle);
				pthread_mutex_unlock(&g_leak_lock);
			}
			return 0;
		}
	}
	if (sel == SWEET_GPU_SEL_GEM_MADVISE) {
		/* The kernel never purges a BO: its MADVISE only checks the handle and answers retained = 1. Mesa's BO cache
		 * calls it on every cached allocation and free (WILLNEED/DONTNEED), a kernel round trip each: 43 % of the
		 * GPU calls in backboardd's profile during a home-screen swipe. Answered here, as the kernel would. */
		((struct sweet_msm_gem_madvise *)data)->retained = 1;
		return 0;
	}
	memset(in, 0, sizeof(in));
	memcpy(in, data, size < want ? size : want);
	if (sel == SWEET_GPU_SEL_GEM_SUBMIT) {
		/* msm keeps the pipe id (MSM_PIPE_3D0 = 0x10) in the low bits of submit.flags; this kernel wants only NO_IMPLICIT there */
		((struct sweet_msm_gem_submit *)in)->flags &= ~0xffffu;
	}
	if (sel == SWEET_GPU_SEL_WAIT_FENCE) {
		rel_timeout(&((struct sweet_msm_wait_fence *)in)->timeout);
	} else if (sel == SWEET_GPU_SEL_GEM_CPU_PREP) {
		rel_timeout(&((struct sweet_msm_gem_cpu_prep *)in)->timeout);
	}
	struct timespec t0;
	if (sel == SWEET_GPU_SEL_WAIT_FENCE) {
		clock_gettime(CLOCK_MONOTONIC, &t0);
	}
	int64_t bc_t0 = (sel == SWEET_GPU_SEL_GEM_NEW || sel == SWEET_GPU_SEL_GEM_CLOSE) ? mono_ns() : 0;
	kern_return_t kr = IOConnectCallStructMethod(g_conn, sel, in, want, out, &outsz);
	if (bc_t0) {
		uint64_t dt = (uint64_t)(mono_ns() - bc_t0);
		if (sel == SWEET_GPU_SEL_GEM_NEW) {
			__atomic_add_fetch(&g_bc_new_ns, dt, __ATOMIC_RELAXED);
			__atomic_add_fetch(&g_bc_new_n, 1, __ATOMIC_RELAXED);
			if (dt > __atomic_load_n(&g_bc_new_max, __ATOMIC_RELAXED)) {
				__atomic_store_n(&g_bc_new_max, dt, __ATOMIC_RELAXED);
			}
		} else {
			__atomic_add_fetch(&g_bc_close_ns, dt, __ATOMIC_RELAXED);
			__atomic_add_fetch(&g_bc_close_n, 1, __ATOMIC_RELAXED);
			if (dt > __atomic_load_n(&g_bc_close_max, __ATOMIC_RELAXED)) {
				__atomic_store_n(&g_bc_close_max, dt, __ATOMIC_RELAXED);
			}
		}
	}
	if (sel == SWEET_GPU_SEL_WAIT_FENCE && kr != KERN_SUCCESS) {
		wait_failed((struct sweet_msm_wait_fence *)in, kr, &t0);
	}
	if (sel == SWEET_GPU_SEL_WAIT_FENCE && kr == KERN_SUCCESS) {
		bo_cache_note_done(((const struct sweet_msm_wait_fence *)in)->fence);
	}
	if (g_trace && kr != KERN_SUCCESS && sel != SWEET_GPU_SEL_WAIT_FENCE) {
		fprintf(stderr, "sweet_drm: selector %#x -> %#x\n", sel, kr);
	}
	if (kr == KERN_SUCCESS && sel == SWEET_GPU_SEL_GEM_NEW) {
		__atomic_add_fetch(&g_bo_new, 1, __ATOMIC_RELAXED);
		if (g_bc_enabled && outsz >= sizeof(struct sweet_msm_gem_new)) {
			bo_cache_note_new(((const struct sweet_msm_gem_new *)out)->handle,
			    ((const struct sweet_msm_gem_new *)in)->size, ((const struct sweet_msm_gem_new *)in)->flags);
		}
		if (g_bolog > 0 && outsz >= sizeof(struct sweet_msm_gem_new)) {
			pthread_mutex_lock(&g_leak_lock);
			leak_new(((const struct sweet_msm_gem_new *)out)->handle, ((const struct sweet_msm_gem_new *)in)->size);
			pthread_mutex_unlock(&g_leak_lock);
		}
	}
	if (g_bc_enabled && kr == KERN_SUCCESS && sel == SWEET_GPU_SEL_GEM_INFO && outsz >= sizeof(struct sweet_msm_gem_info)) {
		const struct sweet_msm_gem_info *gi = (const struct sweet_msm_gem_info *)in;
		if (gi->info == SWEET_MSM_INFO_GET_IOVA) {
			bo_cache_note_iova(gi->handle, ((const struct sweet_msm_gem_info *)out)->value);
		}
	}
	if (kr == KERN_SUCCESS && sel == SWEET_GPU_SEL_GEM_CLOSE) {
		__atomic_add_fetch(&g_bo_close, 1, __ATOMIC_RELAXED);
		if (g_bolog > 0) {
			pthread_mutex_lock(&g_leak_lock);
			leak_close(((const struct sweet_gem_close *)in)->handle);
			pthread_mutex_unlock(&g_leak_lock);
		}
	}
	if (kr == KERN_SUCCESS && g_bolog > 0) {
		bolog_call(sel, in, out, outsz);
	}
	if (kr != KERN_SUCCESS && g_bolog > 0) {
		bolog_fail(sel, in, kr);
	}
	if (kr == KERN_SUCCESS && outsz) {
		memcpy(data, out, outsz < size ? outsz : size);
	}
	return -io_errno(kr);
}

/* ---- libdrm API used by Mesa's freedreno msm backend ---- */

static int sweet_submit(void *data, unsigned long size);

EXPORT int
drmCommandWriteRead(int fd, unsigned long idx, void *data, unsigned long size)
{
	(void)fd;
	if (DRM_COMMAND_BASE + idx == SWEET_GPU_SEL_GEM_SUBMIT) {
		return sweet_submit(data, size);
	}
	return sweet_call((uint32_t)(DRM_COMMAND_BASE + idx), data, size);
}

EXPORT int
drmCommandWrite(int fd, unsigned long idx, void *data, unsigned long size)
{
	return drmCommandWriteRead(fd, idx, data, size);
}

EXPORT int
drmCommandRead(int fd, unsigned long idx, void *data, unsigned long size)
{
	return drmCommandWriteRead(fd, idx, data, size);
}

EXPORT int
drmIoctl(int fd, unsigned long request, void *arg)
{
	unsigned nr = (unsigned)(request & 0xff);
	size_t size = (request >> 16) & 0x3fff;
	int r;

	(void)fd;
	if (nr != DRM_IOCTL_GEM_CLOSE_NR && nr < DRM_COMMAND_BASE) {
		errno = ENOSYS;
		return -1;
	}
	r = sweet_call(nr, arg, size ? size : sel_size(nr));
	if (r) {
		errno = -r;
		return -1;
	}
	return 0;
}

EXPORT drmVersionPtr
drmGetVersion(int fd)
{
	drmVersionPtr v;

	if (!is_ours(fd) && !connect_once()) {
		errno = ENODEV;
		return NULL;
	}
	v = calloc(1, sizeof(*v));
	if (!v) {
		return NULL;
	}
	v->version_major = 1;
	/* 1.4 = FD_VERSION_SOFTPIN. Mesa 25.0.7's legacy (< 1.4) ringbuffer lacks attach_bo (NULL call in fd_batch_create, found on the phone), so the
	 * "sp" submit/ringbuffer path is the only one that works; gallium freedreno still takes the iova of every BO from GEM_INFO(GET_IOVA)
	 * (kernel-assigned) and passes it as `presumed`, which the kernel ignores. No relocations are emitted in this mode. */
	v->version_minor = 4;
	v->name = strdup("msm");
	v->name_len = 3;
	v->date = strdup("20261023");
	v->date_len = 8;
	v->desc = strdup("Heartwood SweetAdreno630");
	v->desc_len = (int)strlen(v->desc);
	return v;
}

EXPORT void
drmFreeVersion(drmVersionPtr v)
{
	if (v) {
		free(v->name);
		free(v->date);
		free(v->desc);
		free(v);
	}
}

/* "msm" (or any name) opens the one GPU connection; the fd is a dup of /dev/null. */
EXPORT int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)name; (void)busid; (void)type;
	if (!connect_once()) {
		errno = ENODEV;
		return -1;
	}
	return open("/dev/null", O_RDWR | O_CLOEXEC);
}

EXPORT int
drmGetCap(int fd, uint64_t cap, uint64_t *value)
{
	(void)fd; (void)cap;
	*value = 0;             /* no syncobj, no prime */
	return 0;
}

/*
 * "Prime fds" for Turnip's dma-buf import (Chlorophyll on Turnip, chl_texture_from_iosurface): an IOSurface made a BO by
 * SURFACE_BO, handed to Vulkan as VkImportMemoryFdInfoKHR. The fd is a dup of /dev/null registered here with the BO's handle
 * and size; drmPrimeFDToHandle answers the handle, sweet_drm_prime_size the size (Turnip's msm_bo_init_dmabuf asks lseek
 * otherwise, patches/mesa-26.2/turnip-ios.patch). Vulkan owns and closes the fd after the import.
 */
EXPORT int sweet_drm_surface_bo(int fd, struct sweet_gpu_surface_bo *io);
#define PRIME_MAX 256
static struct { int fd; uint32_t handle; uint64_t size; } g_prime[PRIME_MAX];
static unsigned g_prime_next;
static pthread_mutex_t g_prime_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * Registering an fd number forgets every earlier entry with that number: these fds are opens of /dev/null, so the
 * number comes back as soon as Vulkan closes one, and a stale entry would then answer drmPrimeFDToHandle and
 * sweet_drm_prime_size for the *next* surface with the previous one's handle and size. That is an import onto the
 * wrong BO (or, when the old size is smaller than the image, Turnip's "real_size < size" refusal: a texture that
 * would not allocate for no visible reason). Slots otherwise fill in order and the oldest is forgotten when full.
 */
static void
prime_forget(int fd)
{
	for (int i = 0; i < PRIME_MAX; i++) {
		if (g_prime[i].fd == fd) {
			memset(&g_prime[i], 0, sizeof(g_prime[i]));
		}
	}
}

EXPORT int
sweet_drm_surface_prime(int surface_id, struct sweet_gpu_surface_bo *out)
{
	memset(out, 0, sizeof(*out));
	out->surface_id = (uint32_t)surface_id;
	int r = sweet_drm_surface_bo(-1, out);
	if (r) {
		errno = -r;
		return -1;
	}
	int pfd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (pfd < 0)
		return -1;
	pthread_mutex_lock(&g_prime_lock);
	prime_forget(pfd);
	int slot = -1;
	for (int i = 0; i < PRIME_MAX && slot < 0; i++)
		if (g_prime[i].fd == 0)
			slot = i;
	if (slot < 0) {
		slot = (int)g_prime_next;
		g_prime_next = (g_prime_next + 1) % PRIME_MAX;
	}
	g_prime[slot].fd = pfd;
	g_prime[slot].handle = out->handle;
	g_prime[slot].size = out->size;
	pthread_mutex_unlock(&g_prime_lock);
	return pfd;
}

EXPORT int64_t
sweet_drm_prime_size(int prime_fd)
{
	int64_t size = -1;
	pthread_mutex_lock(&g_prime_lock);
	for (int i = 0; i < PRIME_MAX; i++)
		if (g_prime[i].fd == prime_fd && prime_fd > 0) {
			size = (int64_t)g_prime[i].size;
			break;
		}
	pthread_mutex_unlock(&g_prime_lock);
	return size;
}

EXPORT int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	(void)fd;
	int r = -1;
	pthread_mutex_lock(&g_prime_lock);
	for (int i = 0; i < PRIME_MAX; i++)
		if (g_prime[i].fd == prime_fd && prime_fd > 0) {
			*handle = g_prime[i].handle;
			r = 0;
			break;
		}
	pthread_mutex_unlock(&g_prime_lock);
	if (r)
		errno = EINVAL;
	return r;
}

EXPORT int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd; (void)handle; (void)flags; (void)prime_fd;
	errno = ENOSYS;
	return -1;
}

/*
 * ---- syncobjs, emulated on the kernel's fences (Turnip) ----
 *
 * Turnip's msm backend needs DRM syncobjs: binary sync objects that a submit signals (MSM_SUBMIT_SYNCOBJ_OUT) or waits for
 * (MSM_SUBMIT_SYNCOBJ_IN), and that the CPU creates, resets, signals and waits on. The kernel has none, but it has one ring and
 * one global fence sequence, so a syncobj is just a state here: unsignaled, signaled, or pending on fence F. A submit's out
 * syncobjs become pending on its fence; its in syncobjs need nothing more than to be submitted already (the ring runs in order);
 * a CPU wait on a pending syncobj is WAIT_FENCE. drmGetCap still reports no DRM_CAP_SYNCOBJ, so Gallium freedreno never takes
 * this path (it uses syncobjs only for fence fds, which are not emulated); Turnip finds syncobjs by creating one.
 */
#define SOBJ_MAX 8192
enum { SOBJ_FREE, SOBJ_UNSIGNALED, SOBJ_SIGNALED, SOBJ_PENDING };
static struct { uint32_t state, fence; } g_sobj[SOBJ_MAX];     /* handle = index, 0 unused */
static uint32_t g_sobj_next = 1;
static pthread_mutex_t g_sobj_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sobj_cv = PTHREAD_COND_INITIALIZER;      /* a syncobj got a fence or was signaled */

#define MSM_SUBMIT_SYNCOBJ_IN   0x08000000u
#define MSM_SUBMIT_SYNCOBJ_OUT  0x04000000u
#define DRM_SYNCOBJ_CREATE_SIGNALED            (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL        (1u << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1u << 1)

struct msm_submit_syncobj { uint32_t handle, flags; uint64_t point; };

static int
sobj_valid(uint32_t h)
{
	return h > 0 && h < SOBJ_MAX && g_sobj[h].state != SOBJ_FREE;
}

static int
sobj_err(int e)
{
	errno = e;
	return -e;
}

static int64_t
mono_ns(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000000000ll + now.tv_nsec;
}

/* WAIT_FENCE on the global sequence until the absolute CLOCK_MONOTONIC deadline: 0, -ETIME or another -errno */
static int
fence_wait_abs(uint32_t fence, int64_t deadline)
{
	struct sweet_msm_wait_fence w;
	memset(&w, 0, sizeof(w));
	w.fence = fence;
	w.queueid = 0;
	int64_t left = deadline - mono_ns();
	if (left < 0) {
		left = 0;
	}
	/* sweet_call converts an absolute timeout to a relative one; hand it the absolute deadline */
	int64_t abs = mono_ns() + left;
	w.timeout.tv_sec = abs / 1000000000ll;
	w.timeout.tv_nsec = abs % 1000000000ll;
	int r = sweet_call(SWEET_GPU_SEL_WAIT_FENCE, &w, sizeof(w));
	return r == -ETIMEDOUT ? -ETIME : r;
}

EXPORT int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd;
	pthread_mutex_lock(&g_sobj_lock);
	for (uint32_t n = 0; n < SOBJ_MAX - 1; n++) {
		uint32_t h = g_sobj_next;
		g_sobj_next = g_sobj_next + 1 < SOBJ_MAX ? g_sobj_next + 1 : 1;
		if (g_sobj[h].state == SOBJ_FREE) {
			g_sobj[h].state = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? SOBJ_SIGNALED : SOBJ_UNSIGNALED;
			g_sobj[h].fence = 0;
			*handle = h;
			pthread_mutex_unlock(&g_sobj_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&g_sobj_lock);
	return sobj_err(ENOMEM);
}

EXPORT int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd;
	pthread_mutex_lock(&g_sobj_lock);
	int ok = sobj_valid(handle);
	if (ok) {
		g_sobj[handle].state = SOBJ_FREE;
	}
	pthread_mutex_unlock(&g_sobj_lock);
	return ok ? 0 : sobj_err(EINVAL);
}

static int
sobj_set(const uint32_t *h, uint32_t n, uint32_t state)
{
	pthread_mutex_lock(&g_sobj_lock);
	for (uint32_t i = 0; i < n; i++) {
		if (!sobj_valid(h[i])) {
			pthread_mutex_unlock(&g_sobj_lock);
			return sobj_err(EINVAL);
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		g_sobj[h[i]].state = state;
		g_sobj[h[i]].fence = 0;
	}
	pthread_cond_broadcast(&g_sobj_cv);
	pthread_mutex_unlock(&g_sobj_lock);
	return 0;
}

EXPORT int
drmSyncobjReset(int fd, const uint32_t *h, uint32_t n)
{
	(void)fd;
	return sobj_set(h, n, SOBJ_UNSIGNALED);
}

EXPORT int
drmSyncobjSignal(int fd, const uint32_t *h, uint32_t n)
{
	(void)fd;
	return sobj_set(h, n, SOBJ_SIGNALED);
}

/* Wait until syncobj h is signaled (0), the deadline passes (-ETIME), or it is unsignaled with no fence and the caller does not
 * wait for submission (-EINVAL). Called and returns with g_sobj_lock held. */
static int
sobj_wait_one(uint32_t h, int64_t deadline, uint32_t flags)
{
	for (;;) {
		if (!sobj_valid(h)) {
			return -EINVAL;
		}
		if (g_sobj[h].state == SOBJ_SIGNALED) {
			return 0;
		}
		if (g_sobj[h].state == SOBJ_PENDING) {
			uint32_t f = g_sobj[h].fence;
			pthread_mutex_unlock(&g_sobj_lock);
			int r = fence_wait_abs(f, deadline);
			pthread_mutex_lock(&g_sobj_lock);
			if (r) {
				return r;
			}
			if (sobj_valid(h) && g_sobj[h].state == SOBJ_PENDING && g_sobj[h].fence == f) {
				g_sobj[h].state = SOBJ_SIGNALED;
			}
			continue;
		}
		if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
			return -EINVAL;
		}
		int64_t left = deadline - mono_ns();
		if (left <= 0) {
			return -ETIME;
		}
		struct timespec rel = { .tv_sec = left / 1000000000ll, .tv_nsec = left % 1000000000ll };
		if (rel.tv_sec > 3600) {
			rel.tv_sec = 3600;
		}
		pthread_cond_timedwait_relative_np(&g_sobj_cv, &g_sobj_lock, &rel);
	}
}

/* Is h signaled now? A pending fence is polled (0 timeout). Called with g_sobj_lock held. */
static int
sobj_poll_one(uint32_t h)
{
	if (g_sobj[h].state == SOBJ_SIGNALED) {
		return 1;
	}
	if (g_sobj[h].state != SOBJ_PENDING) {
		return 0;
	}
	return sobj_wait_one(h, 0, 0) == 0;
}

EXPORT int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
	(void)fd;
	int r = 0;

	pthread_mutex_lock(&g_sobj_lock);
	for (unsigned i = 0; i < num_handles; i++) {
		if (!sobj_valid(handles[i])) {
			pthread_mutex_unlock(&g_sobj_lock);
			return sobj_err(EINVAL);
		}
	}
	if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL || num_handles == 1) {
		for (unsigned i = 0; i < num_handles && r == 0; i++) {
			r = sobj_wait_one(handles[i], timeout_nsec, flags);
		}
		if (r == 0 && first_signaled) {
			*first_signaled = 0;
		}
	} else {
		/* any: poll every 100 us (rare in Turnip: vkWaitForFences with waitAll = false) */
		for (;;) {
			int found = -1, all_unsubmitted = 1;
			for (unsigned i = 0; i < num_handles && found < 0; i++) {
				if (sobj_poll_one(handles[i])) {
					found = (int)i;
				}
				if (g_sobj[handles[i]].state != SOBJ_UNSIGNALED) {
					all_unsubmitted = 0;
				}
			}
			if (found >= 0) {
				if (first_signaled) {
					*first_signaled = (uint32_t)found;
				}
				break;
			}
			if (all_unsubmitted && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
				r = -EINVAL;
				break;
			}
			if (mono_ns() >= timeout_nsec) {
				r = -ETIME;
				break;
			}
			struct timespec rel = { 0, 100000 };
			pthread_cond_timedwait_relative_np(&g_sobj_cv, &g_sobj_lock, &rel);
		}
	}
	pthread_mutex_unlock(&g_sobj_lock);
	return r ? sobj_err(-r) : 0;
}

/* Timelines, transfers and fds are not emulated (no DRM_CAP_SYNCOBJ_TIMELINE: Turnip emulates timelines on binary syncobjs). */
EXPORT int drmSyncobjTimelineSignal(int fd, const uint32_t *h, uint64_t *p, uint32_t n) { (void)fd; (void)h; (void)p; (void)n; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjTimelineWait(int fd, uint32_t *h, uint64_t *p, unsigned n, int64_t t, unsigned f, uint32_t *first) { (void)fd; (void)h; (void)p; (void)n; (void)t; (void)f; (void)first; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjQuery(int fd, uint32_t *h, uint64_t *p, uint32_t n) { (void)fd; (void)h; (void)p; (void)n; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjQuery2(int fd, uint32_t *h, uint64_t *p, uint32_t n, uint32_t f) { (void)fd; (void)h; (void)p; (void)n; (void)f; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjTransfer(int fd, uint32_t dh, uint64_t dp, uint32_t sh, uint64_t sp, uint32_t f) { (void)fd; (void)dh; (void)dp; (void)sh; (void)sp; (void)f; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) { (void)fd; (void)handle; (void)obj_fd; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) { (void)fd; (void)obj_fd; (void)handle; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return sobj_err(ENOSYS); }
EXPORT int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return sobj_err(ENOSYS); }

/*
 * GEM_SUBMIT: the kernel takes no syncobjs (and at least one command), so they are taken off here. In syncobjs must already be
 * signaled or pending (the ring is in order); out syncobjs become pending on the submit's fence. A submit with no command (Turnip
 * signals semaphores that way) is not sent: its fence is the last submitted one.
 */
/* Where a submit's time goes (Chlorophyll's "split" line in bgmtl.log): the kernel round trip sweet_call makes for GEM_SUBMIT,
 * how many there were, the BOs each carried and the slowest one. Turnip hands the kernel every live BO (nr_bos =
 * submit_bo_count), so the BO count is what makes a submit expensive. Read and reset by the caller. */
static uint64_t g_sub_ns, g_sub_max, g_sub_bos;
static unsigned long g_sub_n, g_sub_bomax;
EXPORT void
sweet_drm_submit_stats(uint64_t *ns, uint64_t *max, unsigned long *n, unsigned long *bos, unsigned long *bomax)
{
	*ns = __atomic_load_n(&g_sub_ns, __ATOMIC_RELAXED);
	*max = __atomic_load_n(&g_sub_max, __ATOMIC_RELAXED);
	*n = __atomic_load_n(&g_sub_n, __ATOMIC_RELAXED);
	*bos = __atomic_load_n(&g_sub_bos, __ATOMIC_RELAXED);
	*bomax = __atomic_load_n(&g_sub_bomax, __ATOMIC_RELAXED);
}

/* GEM_NEW/CLOSE kernel round trips and userspace cache hits, for the bgmtl split line. */
EXPORT void
sweet_drm_bo_stats(uint64_t *new_ns, uint64_t *new_max, unsigned long *new_n,
                   uint64_t *close_ns, uint64_t *close_max, unsigned long *close_n,
                   unsigned long *hit_n, unsigned long *cached_n)
{
	*new_ns = __atomic_load_n(&g_bc_new_ns, __ATOMIC_RELAXED);
	*new_max = __atomic_load_n(&g_bc_new_max, __ATOMIC_RELAXED);
	*new_n = __atomic_load_n(&g_bc_new_n, __ATOMIC_RELAXED);
	*close_ns = __atomic_load_n(&g_bc_close_ns, __ATOMIC_RELAXED);
	*close_max = __atomic_load_n(&g_bc_close_max, __ATOMIC_RELAXED);
	*close_n = __atomic_load_n(&g_bc_close_n, __ATOMIC_RELAXED);
	*hit_n = __atomic_load_n(&g_bc_hit_n, __ATOMIC_RELAXED);
	*cached_n = __atomic_load_n(&g_bc_cached_n, __ATOMIC_RELAXED);
}
static int
sweet_submit(void *data, unsigned long size)
{
	struct sweet_msm_gem_submit *req = data;
	const struct msm_submit_syncobj *in = NULL, *out = NULL;
	uint32_t nin = 0, nout = 0, stride = 0;
	int r;

	if (size < sizeof(*req)) {
		return -EINVAL;
	}
	if (req->flags & (MSM_SUBMIT_SYNCOBJ_IN | MSM_SUBMIT_SYNCOBJ_OUT)) {
		stride = req->syncobj_stride ? req->syncobj_stride : sizeof(struct msm_submit_syncobj);
		if (req->flags & MSM_SUBMIT_SYNCOBJ_IN) {
			in = (const void *)(uintptr_t)req->in_syncobjs;
			nin = req->nr_in_syncobjs;
		}
		if (req->flags & MSM_SUBMIT_SYNCOBJ_OUT) {
			out = (const void *)(uintptr_t)req->out_syncobjs;
			nout = req->nr_out_syncobjs;
		}
	}
	pthread_mutex_lock(&g_sobj_lock);
	for (uint32_t i = 0; i < nin; i++) {
		uint32_t h = ((const struct msm_submit_syncobj *)((const uint8_t *)in + i * stride))->handle;
		if (!sobj_valid(h) || g_sobj[h].state == SOBJ_UNSIGNALED) {
			pthread_mutex_unlock(&g_sobj_lock);
			return -EINVAL;   /* what msm answers for a syncobj with no fence */
		}
	}
	for (uint32_t i = 0; i < nout; i++) {
		if (!sobj_valid(((const struct msm_submit_syncobj *)((const uint8_t *)out + i * stride))->handle)) {
			pthread_mutex_unlock(&g_sobj_lock);
			return -EINVAL;
		}
	}
	pthread_mutex_unlock(&g_sobj_lock);

	struct sweet_msm_gem_submit k = *req;
	k.flags &= ~(MSM_SUBMIT_SYNCOBJ_IN | MSM_SUBMIT_SYNCOBJ_OUT);
	k.in_syncobjs = k.out_syncobjs = 0;
	k.nr_in_syncobjs = k.nr_out_syncobjs = k.syncobj_stride = 0;
	const struct sweet_msm_gem_submit_bo *sbos = (const struct sweet_msm_gem_submit_bo *)(uintptr_t)req->bos;
	if (k.nr_cmds == 0) {
		struct sweet_gpu_info info;
		memset(&info, 0, sizeof(info));
		r = sweet_call(SWEET_GPU_SEL_INFO, &info, sizeof(info));
		k.fence = info.last_fence;
		k.fence_fd = -1;
	} else {
		/* Flag these BOs while the kernel submission runs: a GEM_CLOSE that races it must not enter the cache
		 * without the fence this submit is about to hand out. */
		if (g_bc_enabled && sbos && k.nr_bos <= 4096) {
			pthread_mutex_lock(&g_bc_lock);
			for (uint32_t i = 0; i < k.nr_bos; i++) {
				uint32_t h = sbos[i].handle;
				if (h > 0 && h < BO_CACHE_HANDLES && g_bc_live[h].in_use) {
					g_bc_live[h].in_submit++;
				}
			}
			pthread_mutex_unlock(&g_bc_lock);
		}
		int64_t t0 = mono_ns();
		r = sweet_call(SWEET_GPU_SEL_GEM_SUBMIT, &k, sizeof(k));
		uint64_t dt = (uint64_t)(mono_ns() - t0);
		__atomic_add_fetch(&g_sub_ns, dt, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_sub_bos, k.nr_bos, __ATOMIC_RELAXED);
		__atomic_add_fetch(&g_sub_n, 1, __ATOMIC_RELAXED);
		if (dt > __atomic_load_n(&g_sub_max, __ATOMIC_RELAXED))
			__atomic_store_n(&g_sub_max, dt, __ATOMIC_RELAXED);
		if (k.nr_bos > __atomic_load_n(&g_sub_bomax, __ATOMIC_RELAXED))
			__atomic_store_n(&g_sub_bomax, k.nr_bos, __ATOMIC_RELAXED);
		if (g_bc_enabled && sbos && k.nr_bos <= 4096) {
			pthread_mutex_lock(&g_bc_lock);
			for (uint32_t i = 0; i < k.nr_bos; i++) {
				uint32_t h = sbos[i].handle;
				if (h > 0 && h < BO_CACHE_HANDLES && g_bc_live[h].in_use) {
					if (g_bc_live[h].in_submit > 0) {
						g_bc_live[h].in_submit--;
					}
					if (r == 0 && k.fence != 0 && fence_after(k.fence, g_bc_live[h].last_fence)) {
						g_bc_live[h].last_fence = k.fence;
					}
				}
			}
			pthread_mutex_unlock(&g_bc_lock);
		}
	}
	if (r) {
		return r;
	}
	req->fence = k.fence;
	req->fence_fd = k.fence_fd;
	if (nout) {
		pthread_mutex_lock(&g_sobj_lock);
		for (uint32_t i = 0; i < nout; i++) {
			uint32_t h = ((const struct msm_submit_syncobj *)((const uint8_t *)out + i * stride))->handle;
			if (sobj_valid(h)) {
				g_sobj[h].state = k.fence ? SOBJ_PENDING : SOBJ_SIGNALED;
				g_sobj[h].fence = k.fence;
			}
		}
		pthread_cond_broadcast(&g_sobj_cv);
		pthread_mutex_unlock(&g_sobj_lock);
	}
	return 0;
}

/* ---- device enumeration (Vulkan's drmGetDevices2): one platform device whose render node is /dev/null ---- */

#define DRM_NODE_PRIMARY 0
#define DRM_NODE_RENDER  2
#define DRM_NODE_MAX     3
#define DRM_BUS_PLATFORM 2

typedef struct { char fullname[512]; } drmPlatformBusInfo;
typedef struct { char **compatible; } drmPlatformDeviceInfo;
typedef struct _drmDevice {
	char **nodes;
	int available_nodes;
	int bustype;
	union { drmPlatformBusInfo *platform; void *any; } businfo;
	union { drmPlatformDeviceInfo *platform; void *any; } deviceinfo;
} drmDevice, *drmDevicePtr;

static drmDevicePtr
sweet_device(void)
{
	struct blob {
		drmDevice dev;
		char *nodes[DRM_NODE_MAX];
		drmPlatformBusInfo bus;
		drmPlatformDeviceInfo info;
		char *compat[2];
	} *b = calloc(1, sizeof(*b));
	if (!b) {
		return NULL;
	}
	b->nodes[DRM_NODE_PRIMARY] = "";              /* no primary node: stat() fails, no KMS */
	b->nodes[1] = "";
	b->nodes[DRM_NODE_RENDER] = "/dev/null";      /* every /dev/null fd is THE connection (is_ours) */
	b->dev.nodes = b->nodes;
	b->dev.available_nodes = 1 << DRM_NODE_RENDER;
	b->dev.bustype = DRM_BUS_PLATFORM;
	snprintf(b->bus.fullname, sizeof(b->bus.fullname), "/soc/gpu@5000000");
	b->compat[0] = "qcom,adreno-630.2";
	b->info.compatible = b->compat;
	b->dev.businfo.platform = &b->bus;
	b->dev.deviceinfo.platform = &b->info;
	return &b->dev;
}

EXPORT int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
	(void)flags;
	if (!connect_once()) {
		return 0;
	}
	if (devices == NULL) {
		return 1;
	}
	if (max_devices < 1) {
		return 0;
	}
	devices[0] = sweet_device();
	return devices[0] ? 1 : -ENOMEM;
}

EXPORT int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)flags;
	if (!is_ours(fd) && !connect_once()) {
		return -ENODEV;
	}
	*device = sweet_device();
	return *device ? 0 : -ENOMEM;
}

EXPORT int
drmGetDevice(int fd, drmDevicePtr *device)
{
	return drmGetDevice2(fd, 0, device);
}

EXPORT void
drmFreeDevice(drmDevicePtr *device)
{
	if (device && *device) {
		free(*device);   /* one allocation (struct blob) */
		*device = NULL;
	}
}

EXPORT void
drmFreeDevices(drmDevicePtr devices[], int count)
{
	for (int i = 0; devices && i < count; i++) {
		drmFreeDevice(&devices[i]);
	}
}

EXPORT int
drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
	return a && b && a->bustype == b->bustype;
}

/* ---- mmap of a BO: offset = BO handle (GEM_INFO GET_OFFSET) ---- */

static void *sweet_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
static int sweet_munmap(void *addr, size_t len);

/* Direct entry points: the Mesa patch (freedreno_bo.c) calls these instead of relying on dyld interposing. */
EXPORT void *
sweet_drm_mmap(int fd, size_t len, uint64_t off)
{
	return sweet_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
}

static void *
sweet_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;

	if (!is_ours(fd)) {
		return mmap(addr, len, prot, flags, fd, off);
	}
	kern_return_t kr = IOConnectMapMemory64(g_conn, (uint32_t)off, mach_task_self(), &a, &s,
	    kIOMapAnywhere | kIOMapWriteCombineCache);
	if (kr != KERN_SUCCESS || s < len) {
		if (kr == KERN_SUCCESS) {
			IOConnectUnmapMemory64(g_conn, (uint32_t)off, mach_task_self(), a);
		}
		if (g_bolog > 0) {
			char b[160];
			int n = snprintf(b, sizeof(b), "%llu mmap FAIL h=%u len=%zu got=%llu kr=%#x\n", bolog_us(), (uint32_t)off, len,
			    (unsigned long long)s, (unsigned)kr);
			if (n > 0) bolog_line(b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b)));
		}
		errno = kr == KERN_SUCCESS ? EINVAL : io_errno(kr);
		return MAP_FAILED;
	}
	pthread_mutex_lock(&g_lock);
	if (g_nmaps < sizeof(g_maps) / sizeof(g_maps[0])) {
		g_maps[g_nmaps].addr = (void *)(uintptr_t)a;
		g_maps[g_nmaps].handle = (uint32_t)off;
		g_maps[g_nmaps].len = len;
		g_nmaps++;
	} else if (g_bolog > 0) {
		static int warned;
		if (__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED) == 0) {
			char b[120];
			int n = snprintf(b, sizeof(b), "%llu maps table full at %u (unmap may not find its handle)\n", bolog_us(), g_nmaps);
			if (n > 0) bolog_line(b, (size_t)n);
		}
	}
	pthread_mutex_unlock(&g_lock);
	return (void *)(uintptr_t)a;
}

static int
sweet_munmap(void *addr, size_t len)
{
	int found = 0;
	uint32_t handle = 0;

	pthread_mutex_lock(&g_lock);
	for (unsigned i = 0; i < g_nmaps; i++) {
		if (g_maps[i].addr == addr) {
			handle = g_maps[i].handle;
			g_maps[i] = g_maps[--g_nmaps];
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (found) {
		return IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)addr) == KERN_SUCCESS ? 0 : -1;
	}
	return munmap(addr, len);
}

EXPORT int
sweet_drm_munmap(void *addr, size_t len)
{
	return sweet_munmap(addr, len);
}

/* Heartwood additions (not msm): IOSurface memory as a BO, cache maintenance, device info. */
EXPORT int
sweet_drm_surface_bo(int fd, struct sweet_gpu_surface_bo *io)
{
	static int minor = -1;   /* INFO.abi_minor: the 112-byte (minor 1) struct only when the kernel has it, the 48-byte V1 struct otherwise */
	(void)fd;
	if (minor < 0) {
		struct sweet_gpu_info inf;
		memset(&inf, 0, sizeof(inf));
		minor = sweet_call(SWEET_GPU_SEL_INFO, &inf, sizeof(inf)) == 0 ? (int)inf.abi_minor : 0;
		if (minor >= 1)
			g_sbo_size = minor >= 2 ? SWEET_GPU_SURFACE_BO_MINOR2_SIZE : SWEET_GPU_SURFACE_BO_MINOR1_SIZE;
	}
	return sweet_call(SWEET_GPU_SEL_SURFACE_BO, io, g_sbo_size);
}

/* Close a BO handle (SURFACE_BO makes one per surface; a writable alias is unmapped by the kernel at this point). */
EXPORT int
sweet_drm_gem_close(int fd, uint32_t handle)
{
	struct sweet_gem_close a = { .handle = handle };

	(void)fd;
	return sweet_call(SWEET_GPU_SEL_GEM_CLOSE, &a, sizeof(a));
}

EXPORT int
sweet_drm_bo_sync(int fd, uint32_t handle, uint64_t offset, uint64_t size)
{
	struct sweet_gpu_bo_sync a = { .handle = handle, .offset = offset, .size = size };

	(void)fd;
	return sweet_call(SWEET_GPU_SEL_BO_SYNC, &a, sizeof(a));
}

EXPORT int
sweet_drm_info(int fd, struct sweet_gpu_info *out)
{
	(void)fd;
	return sweet_call(SWEET_GPU_SEL_INFO, out, sizeof(*out));
}

struct interpose_tuple { const void *replacement, *replacee; };
__attribute__((used)) static const struct interpose_tuple interpose_mmap
    __attribute__((section("__DATA,__interpose"))) = { (const void *)sweet_mmap, (const void *)mmap };
__attribute__((used)) static const struct interpose_tuple interpose_munmap
    __attribute__((section("__DATA,__interpose"))) = { (const void *)sweet_munmap, (const void *)munmap };
