/*
 * pandora_hidserver: publishes IOHIDEventServer (and the HID event system's other Mach names) and
 * answers every request with a MIG error, so a client that waits for the service returns instead
 * of blocking for good.
 *
 * Why it exists: with our kernel, backboardd's main thread parks in IOKit inside
 * BackBoardHIDEventFoundation; the code there references the constant "IOHIDEventServer"
 * (IOKit.framework, IPSW dyld cache, IOKit+0x4e644 -> 0x18e5ea2e8) and waits for that Mach
 * service, which nothing publishes on this phone. tools/fairplay/pandora_fairplayd.c is the same
 * idea for one launchd job; this one is started as its own job (see the plist next to it).
 */
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *sp);
extern kern_return_t bootstrap_register(mach_port_t bp, const char *service_name, mach_port_t sp);

static const char *const services[] = {
	"IOHIDEventServer",
	"com.apple.iohid.eventsystem",
	"com.apple.iohid.eventservice",
};

static int console = -1;

static void note(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	os_log(OS_LOG_DEFAULT, "pandora_hidserver: %{public}s", line);
	if (console >= 0) {
		dprintf(console, "PANDORA HIDSERVER: %s\n", line);
	}
}

int main(void)
{
	console = open("/dev/console", O_WRONLY | O_NOCTTY);
	mach_port_t set = MACH_PORT_NULL;
	kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
	if (kr != KERN_SUCCESS) {
		note("no port set: %#x", kr);
		return 1;
	}
	unsigned held = 0;
	for (unsigned i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		mach_port_t port = MACH_PORT_NULL;
		kr = bootstrap_check_in(bootstrap_port, services[i], &port);
		if (kr != KERN_SUCCESS) {
			/* the job may not declare the name: try to claim it outright */
			mach_port_t mine = MACH_PORT_NULL;
			if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine) == KERN_SUCCESS) {
				kr = bootstrap_register(bootstrap_port, services[i], mine);
				if (kr == KERN_SUCCESS) {
					port = mine;
				}
			}
		}
		if (kr == KERN_SUCCESS) {
			kr = mach_port_move_member(mach_task_self(), port, set);
			held += kr == KERN_SUCCESS;
		}
		note("%s: check-in %#x", services[i], kr);
	}
	if (held == 0) {
		note("no service could be held");
		return 1;
	}

	static union {
		mach_msg_header_t head;
		uint8_t bytes[64 * 1024];
	} in;
	unsigned seen = 0;
	for (;;) {
		kr = mach_msg(&in.head, MACH_RCV_MSG, 0, sizeof(in), set, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != MACH_MSG_SUCCESS) {
			note("receive %#x", kr);
			continue;
		}
		const mach_msg_bits_t reply_type = MACH_MSGH_BITS_REMOTE(in.head.msgh_bits);
		const mach_port_t reply = in.head.msgh_remote_port;
		if (seen < 64) {
			seen++;
			note("message %d size %u on %#x, reply port %#x", in.head.msgh_id, in.head.msgh_size,
			    in.head.msgh_local_port, reply);
		}
		if (reply != MACH_PORT_NULL && reply_type != 0) {
			mig_reply_error_t out;
			memset(&out, 0, sizeof(out));
			out.Head.msgh_bits = MACH_MSGH_BITS(reply_type, 0);
			out.Head.msgh_size = sizeof(out);
			out.Head.msgh_remote_port = reply;
			out.Head.msgh_local_port = MACH_PORT_NULL;
			out.Head.msgh_id = in.head.msgh_id + 100;
			out.NDR = NDR_record;
			out.RetCode = MIG_BAD_ID;
			kr = mach_msg(&out.Head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(out), 0, MACH_PORT_NULL, 100,
			    MACH_PORT_NULL);
			if (kr == MACH_MSG_SUCCESS) {
				in.head.msgh_remote_port = MACH_PORT_NULL;
			}
		}
		mach_msg_destroy(&in.head);
	}
}
