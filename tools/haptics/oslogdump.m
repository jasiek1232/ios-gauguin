/*
 * oslogdump: print iOS unified-log entries on the phone, for bring-up.
 *   oslogdump [-p PROCESS] [-s SECONDS_BACK] [-g TEXT]
 * Default: the last 120 s, all processes. -g keeps entries whose message,
 * subsystem or category contains TEXT (case-insensitive).
 * Opens the local log store with OSLogStore's private localStoreAndReturnError:
 * (entitlement com.apple.logging.local-store), else the system scope.
 */
#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <objc/message.h>

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *proc = nil, *grep = nil;
		double back = 120;
		int c;
		while ((c = getopt(argc, argv, "p:s:g:")) != -1) {
			if (c == 'p') {
				proc = [NSString stringWithUTF8String:optarg];
			} else if (c == 's') {
				back = atof(optarg);
			} else if (c == 'g') {
				grep = [NSString stringWithUTF8String:optarg];
			} else {
				fprintf(stderr, "usage: oslogdump [-p PROCESS] [-s SECONDS_BACK] [-g TEXT]\n");
				return 2;
			}
		}
		NSError *err = nil;
		OSLogStore *store = nil;
		SEL local = NSSelectorFromString(@"localStoreAndReturnError:");	/* marked macOS-only in the SDK */
		if ([OSLogStore respondsToSelector:local]) {
			store = ((OSLogStore * (*)(id, SEL, NSError **))objc_msgSend)([OSLogStore class], local, &err);
			if (!store) {
				fprintf(stderr, "localStore: %s\n", err.description.UTF8String);
			}
		}
		if (!store) {
			err = nil;
			store = [OSLogStore storeWithScope:(OSLogStoreScope)0 error:&err];
			if (!store) {
				fprintf(stderr, "system scope: %s\n", err.description.UTF8String);
				return 1;
			}
			fprintf(stderr, "using system scope\n");
		}
		OSLogPosition *pos = [store positionWithDate:[NSDate dateWithTimeIntervalSinceNow:-back]];
		NSPredicate *pred = proc ? [NSPredicate predicateWithFormat:@"process == %@", proc] : nil;
		OSLogEnumerator *en = [store entriesEnumeratorWithOptions:0 position:pos predicate:pred error:&err];
		if (!en) {
			fprintf(stderr, "enumerator: %s\n", err.description.UTF8String);
			return 1;
		}
		NSDateFormatter *df = [NSDateFormatter new];
		df.dateFormat = @"HH:mm:ss.SSS";
		unsigned long n = 0;
		for (OSLogEntry *e in en) {
			NSString *proc_name = @"", *sub = @"", *cat = @"";
			int pid = 0;
			if ([e isKindOfClass:[OSLogEntryLog class]]) {
				OSLogEntryLog *l = (OSLogEntryLog *)e;
				proc_name = l.process ?: @"";
				pid = l.processIdentifier;
				sub = l.subsystem ?: @"";
				cat = l.category ?: @"";
			}
			NSString *msg = e.composedMessage ?: @"";
			if (grep && [msg rangeOfString:grep options:NSCaseInsensitiveSearch].location == NSNotFound &&
			    [sub rangeOfString:grep options:NSCaseInsensitiveSearch].location == NSNotFound &&
			    [cat rangeOfString:grep options:NSCaseInsensitiveSearch].location == NSNotFound) {
				continue;
			}
			printf("%s %s[%d] %s:%s %s\n", [df stringFromDate:e.date].UTF8String, proc_name.UTF8String, pid,
			    sub.UTF8String, cat.UTF8String, msg.UTF8String);
			n++;
		}
		fprintf(stderr, "%lu entries\n", n);
	}
	return 0;
}
