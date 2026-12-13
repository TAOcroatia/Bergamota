/*
 * sweetfbstat: read the SweetFramebuffer's counters over a sysctl, instead of the truncated IOLog line.
 *   sweetfbstat           kern.sweet_fb        one key=value line (mode, hz, swaps_s, copy_us, latch_wait_us, pool_*)
 *   sweetfbstat trace     kern.sweet_fb_trace  the last 128 swaps: arrival, MDP handoff, latch, release, SwapWait
 * Both are kernel strings (patch 0210 for the stats, 0228 for the trace); the console only prints the first ~500
 * bytes of the stats line, which cuts off copy_us/latch_wait_us, so this is what makes the display path measurable.
 * iOS 18/26, arm64e; no entitlement needed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>

static int
dump(const char *name)
{
	size_t len = 0;
	if (sysctlbyname(name, NULL, &len, NULL, 0) != 0) {
		perror(name);
		return 1;
	}
	char *buf = malloc(len + 2);
	if (buf == NULL) {
		perror("malloc");
		return 1;
	}
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		perror(name);
		free(buf);
		return 1;
	}
	buf[len] = '\0';
	fputs(buf, stdout);
	if (len == 0 || buf[len - 1] != '\n') {
		fputc('\n', stdout);
	}
	free(buf);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "trace") == 0) {
		return dump("kern.sweet_fb_trace");
	}
	return dump("kern.sweet_fb");
}
