/*
 * oslogdump: print iOS unified-log entries on the phone, for bring-up.
 *   oslogdump [-p PROCESS] [-s SECONDS_BACK] [-g TEXT]   stored entries since SECONDS_BACK (default 120)
 *   oslogdump -l SECONDS [-p PROCESS] [-g TEXT]           live stream for SECONDS
 * OSLOGDUMP_FLAGS=N (with -l): the live stream's flags (setFlags:, as `log stream
 * --level info/debug` sets them), to also get info and debug messages.
 * -g keeps entries whose message, subsystem or category contains TEXT
 * (case-insensitive). Uses LoggingSupport's OSLogEventStore /
 * OSLogEventLiveStore (the classes behind the log tool), looked up at run
 * time, so no private headers are needed.
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static NSString *gProc, *gGrep;
static unsigned long gCount;
static NSDateFormatter *gDF;

static id
msg0(id obj, NSString *sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(obj, NSSelectorFromString(sel));
}

static id
msg1(id obj, NSString *sel, id arg)
{
	return ((id (*)(id, SEL, id))objc_msgSend)(obj, NSSelectorFromString(sel), arg);
}

static NSString *
str(id proxy, NSString *key)
{
	@try {
		id v = [proxy valueForKey:key];
		return v ? [v description] : @"";
	} @catch (NSException *e) {
		return @"";
	}
}

static void
show(id proxy)
{
	NSString *msg = str(proxy, @"composedMessage"), *sub = str(proxy, @"subsystem"), *cat = str(proxy, @"category");
	NSString *proc = str(proxy, @"process"), *pid = str(proxy, @"processIdentifier");
	if (gProc && ![proc isEqualToString:gProc]) {
		return;
	}
	if (gGrep && [msg rangeOfString:gGrep options:NSCaseInsensitiveSearch].location == NSNotFound &&
	    [sub rangeOfString:gGrep options:NSCaseInsensitiveSearch].location == NSNotFound &&
	    [cat rangeOfString:gGrep options:NSCaseInsensitiveSearch].location == NSNotFound) {
		return;
	}
	id date = nil;
	@try {
		date = [proxy valueForKey:@"date"];
	} @catch (NSException *e) {
	}
	NSString *t = [date isKindOfClass:[NSDate class]] ? [gDF stringFromDate:date] : @"?";
	printf("%s %s[%s] %s:%s %s\n", t.UTF8String, proc.UTF8String, pid.UTF8String, sub.UTF8String, cat.UTF8String,
	    msg.UTF8String);
	fflush(stdout);
	gCount++;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		double back = 120, live = 0;
		int c;
		while ((c = getopt(argc, argv, "p:s:g:l:")) != -1) {
			if (c == 'p') {
				gProc = [NSString stringWithUTF8String:optarg];
			} else if (c == 's') {
				back = atof(optarg);
			} else if (c == 'g') {
				gGrep = [NSString stringWithUTF8String:optarg];
			} else if (c == 'l') {
				live = atof(optarg);
			} else {
				fprintf(stderr, "usage: oslogdump [-l SECONDS] [-p PROCESS] [-s SECONDS_BACK] [-g TEXT]\n");
				return 2;
			}
		}
		gDF = [NSDateFormatter new];
		gDF.dateFormat = @"HH:mm:ss.SSS";
		if (!dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW)) {
			fprintf(stderr, "LoggingSupport: %s\n", dlerror());
			return 1;
		}
		NSPredicate *pred = gProc ? [NSPredicate predicateWithFormat:@"process == %@", gProc] : nil;
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		__block id stream = nil;
		void (^onEvent)(id) = ^(id proxy) {
			show(proxy);
		};
		if (live > 0) {
			Class LS = NSClassFromString(@"OSLogEventLiveStore");
			id store = LS ? msg0(LS, @"liveLocalStore") : nil;
			if (!store) {
				fprintf(stderr, "no OSLogEventLiveStore\n");
				return 1;
			}
			msg1(store, @"prepareWithCompletionHandler:", ^(id source, NSError *err) {
				if (!source) {
					fprintf(stderr, "live prepare: %s\n", err.description.UTF8String);
					dispatch_semaphore_signal(done);
					return;
				}
				stream = msg1([NSClassFromString(@"OSLogEventLiveStream") alloc], @"initWithLiveSource:", source);
				msg1(stream, @"setEventHandler:", onEvent);
				if (pred) {
					msg1(stream, @"setFilterPredicate:", pred);
				}
				const char *fl = getenv("OSLOGDUMP_FLAGS");
				if (fl && [stream respondsToSelector:NSSelectorFromString(@"setFlags:")]) {
					unsigned long long f = strtoull(fl, NULL, 0);
					((void (*)(id, SEL, unsigned long long))objc_msgSend)(stream, NSSelectorFromString(@"setFlags:"), f);
					fprintf(stderr, "live flags %#llx\n", f);
				} else if (fl) {
					fprintf(stderr, "the live stream has no setFlags:\n");
				}
				msg1(stream, @"setInvalidationHandler:", ^(int reason, id pos) {
					fprintf(stderr, "live stream ended (%d)\n", reason);
					dispatch_semaphore_signal(done);
				});
				msg0(stream, @"activate");
				fprintf(stderr, "live for %.0f s\n", live);
			});
			dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(live * NSEC_PER_SEC)));
		} else {
			Class ES = NSClassFromString(@"OSLogEventStore");
			id store = ES ? msg0(ES, @"localStore") : nil;
			if (!store) {
				fprintf(stderr, "no OSLogEventStore\n");
				return 1;
			}
			msg1(store, @"prepareWithCompletionHandler:", ^(id source, NSError *err) {
				if (!source) {
					fprintf(stderr, "prepare: %s\n", err.description.UTF8String);
					dispatch_semaphore_signal(done);
					return;
				}
				stream = msg1([NSClassFromString(@"OSLogEventStream") alloc], @"initWithSource:", source);
				msg1(stream, @"setEventHandler:", onEvent);
				if (pred) {
					msg1(stream, @"setFilterPredicate:", pred);
				}
				msg1(stream, @"setInvalidationHandler:", ^(int reason, id pos) {
					dispatch_semaphore_signal(done);
				});
				msg1(stream, @"activateStreamFromDate:", [NSDate dateWithTimeIntervalSinceNow:-back]);
			});
			dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_SEC));
		}
		fprintf(stderr, "%lu entries\n", gCount);
	}
	return 0;
}
