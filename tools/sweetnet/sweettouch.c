/*
 * sweettouch: synthetic touch and buttons over SSH, for testing without hands on the phone.
 *   sweettouch tap X Y                     one finger, points (375x812 space of the iPhone11,8 userland)
 *   sweettouch swipe X1 Y1 X2 Y2 [MS] [HOLD]  drag, default 300 ms; HOLD keeps the finger down that
 *                                          many ms at the end (the app switcher needs a stopped finger)
 *   sweettouch home | lock                 Home (menu) / Power (lock) button press
 *   sweettouch wake | unlock               undim / undim then swipe up from the bottom edge
 *   sweettouch awake SECONDS               undim every 5 s in the background (the panel auto-locks in ~30 s)
 * Events go into the HID event system (IOHIDEventSystemClientDispatchEvent) like a digitizer's, with the
 * entitlement com.apple.private.hid.client.event-dispatch (touch.entitlements). iOS 18, arm64e + pacstrip.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreate(CFAllocatorRef);
extern void IOHIDEventSystemClientDispatchEvent(IOHIDEventSystemClientRef, IOHIDEventRef);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef, uint64_t ts, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t eventMask, uint32_t buttonMask, double x, double y, double z, double pressure,
    double twist, bool range, bool touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef, uint64_t ts, uint32_t index, uint32_t identity,
    uint32_t eventMask, double x, double y, double z, double pressure, double twist, bool range, bool touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef, uint64_t ts, uint32_t page, uint32_t usage,
    bool down, uint32_t flags);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef, uint32_t field, int64_t value);
extern void IOHIDEventSetSenderID(IOHIDEventRef, uint64_t);

#define W 375.0
#define H 812.0
#define kIOHIDDigitizerTransducerTypeHand 3
#define kIOHIDDigitizerEventRange 0x1
#define kIOHIDDigitizerEventTouch 0x2
#define kIOHIDDigitizerEventPosition 0x4
/* The kernel's sweet_hid_touch marks a touch that starts within 48 pixels of a screen edge with this flag for its
 * whole life (xnu patch 0071). UIKit's home/app-switcher gesture recognizer requires it: a synthetic swipe that
 * starts on the bottom edge but lacks the flag is ignored by an app, while the lock screen's own swipe accepts it. */
#define kIOHIDDigitizerEventFromEdgeTip (1u << 11)
#define EDGE 48.0
#define kIOHIDEventFieldDigitizerIsDisplayIntegrated 0xb0019
#define SENDER 0x8000000817319372ULL            /* any fixed id: events are attributed to this "digitizer" */

static IOHIDEventSystemClientRef cli;
static int g_edge;                              /* the current gesture started on an edge */

static void
finger(double x, double y, bool touch, uint32_t mask)
{
	uint64_t t = mach_absolute_time();
	if (g_edge)
		mask |= kIOHIDDigitizerEventFromEdgeTip;
	IOHIDEventRef hand = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, t, kIOHIDDigitizerTransducerTypeHand, 0, 0,
	    mask, 0, 0, 0, 0, 0, 0, touch, touch, 0);
	IOHIDEventSetIntegerValue(hand, kIOHIDEventFieldDigitizerIsDisplayIntegrated, 1);
	IOHIDEventRef f = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, t, 1, 2, mask, x / W, y / H, 0,
	    touch ? 1.0 : 0, 0, touch, touch, 0);
	IOHIDEventAppendEvent(hand, f, 0);
	IOHIDEventSetSenderID(hand, SENDER);
	IOHIDEventSystemClientDispatchEvent(cli, hand);
	CFRelease(f);
	CFRelease(hand);
}

static int
on_edge(double x, double y)
{
	return x <= EDGE || x >= W - EDGE || y <= EDGE || y >= H - EDGE;
}

/* SpringBoardServices' SBSUndimScreen turns the panel on like a touch, without the power button's sleep toggle */
static int
undim(void)
{
	static void (*fn)(void);
	if (!fn) {
		void *h = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
		fn = h ? (void (*)(void))dlsym(h, "SBSUndimScreen") : NULL;
	}
	if (!fn)
		return -1;
	fn();
	return 0;
}

static void button(uint32_t page, uint32_t usage)
{
	for (int down = 1; down >= 0; down--) {
		IOHIDEventRef e = IOHIDEventCreateKeyboardEvent(kCFAllocatorDefault, mach_absolute_time(), page, usage, down, 0);
		IOHIDEventSetSenderID(e, SENDER);
		IOHIDEventSystemClientDispatchEvent(cli, e);
		CFRelease(e);
		usleep(80000);
	}
}

static void swipe(double x1, double y1, double x2, double y2, int ms, int hold)
{
	int steps = ms / 8 > 2 ? ms / 8 : 2;
	g_edge = on_edge(x1, y1);
	finger(x1, y1, true, kIOHIDDigitizerEventRange | kIOHIDDigitizerEventTouch);
	for (int i = 1; i <= steps; i++) {
		usleep(8000);
		finger(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps, true, kIOHIDDigitizerEventPosition);
	}
	/* A hold is the finger resting where the drag ended: UIKit opens the app switcher when an
	 * upward drag stops for ~0.3 s. Keep the digitizer updating so the gesture does not time out. */
	for (int t = 0; t < hold; t += 25) {
		usleep(25000);
		finger(x2, y2, true, kIOHIDDigitizerEventPosition);
	}
	finger(x2, y2, false, kIOHIDDigitizerEventRange | kIOHIDDigitizerEventTouch);
	g_edge = 0;
}

int main(int argc, char **argv)
{
	cli = IOHIDEventSystemClientCreate(kCFAllocatorDefault);
	if (!cli) {
		fprintf(stderr, "sweettouch: no HID event system client\n");
		return 1;
	}
	if (argc == 4 && !strcmp(argv[1], "tap")) {
		double x = atof(argv[2]), y = atof(argv[3]);
		g_edge = on_edge(x, y);
		finger(x, y, true, kIOHIDDigitizerEventRange | kIOHIDDigitizerEventTouch);
		usleep(60000);
		finger(x, y, false, kIOHIDDigitizerEventRange | kIOHIDDigitizerEventTouch);
		g_edge = 0;
	} else if ((argc == 6 || argc == 7 || argc == 8) && !strcmp(argv[1], "swipe")) {
		swipe(atof(argv[2]), atof(argv[3]), atof(argv[4]), atof(argv[5]),
		    argc >= 7 ? atoi(argv[6]) : 300, argc == 8 ? atoi(argv[7]) : 0);
	} else if (argc == 2 && !strcmp(argv[1], "home")) {
		button(0x0c, 0x40);     /* consumer page, menu */
	} else if (argc == 2 && !strcmp(argv[1], "lock")) {
		button(0x0c, 0x30);     /* consumer page, power */
	} else if (argc == 2 && !strcmp(argv[1], "wake")) {
		if (undim() != 0)
			button(0x0c, 0x40);
	} else if (argc == 2 && !strcmp(argv[1], "unlock")) {
		if (undim() != 0)
			button(0x0c, 0x40);
		usleep(600000);
		swipe(W / 2, H - 4, W / 2, H * 0.35, 250, 0);
	} else if (argc == 3 && !strcmp(argv[1], "awake")) {
		int secs = atoi(argv[2]);
		if (fork() != 0)
			return 0;
		setsid();
		for (int t = 0; t < secs; t += 5) {
			undim();
			sleep(5);
		}
		return 0;
	} else {
		fprintf(stderr, "usage: sweettouch tap X Y | swipe X1 Y1 X2 Y2 [MS [HOLDMS]] | home | lock | wake | unlock | awake SECONDS   (points, 375x812)\n");
		return 2;
	}
	usleep(50000);
	return 0;
}
