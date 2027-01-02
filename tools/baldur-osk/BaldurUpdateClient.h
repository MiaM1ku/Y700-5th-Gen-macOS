// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurUpdateClient.h: Lightweight Unix-socket client for /private/var/run/baldur-update.sock
#pragma once

#import <Foundation/Foundation.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static NSString *const kBaldurUpdateSockPath = @"/private/var/run/baldur-update.sock";
static NSString *const kBaldurUpdateManifestPrefKey = @"BaldurUpdateManifestURL";

static NSDictionary *baldurUpdateSendRequest(NSString *cmd, NSString *arg, BOOL force) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kBaldurUpdateSockPath.UTF8String, sizeof(addr.sun_path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return nil;
    }

    NSMutableDictionary *payload = [NSMutableDictionary dictionary];
    payload[@"cmd"] = cmd ?: @"status";
    if (arg.length > 0) payload[@"arg"] = arg;
    if (force) payload[@"force"] = @YES;
    NSData *reqData = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
    if (reqData.length > 0) {
        (void)write(fd, reqData.bytes, reqData.length);
        (void)write(fd, "\n", 1);
    }

    NSMutableData *resp = [NSMutableData data];
    char buf[1024];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        [resp appendBytes:buf length:(NSUInteger)n];
        if (memchr(buf, '\n', (size_t)n)) break;
    }
    close(fd);
    if (resp.length == 0) return nil;
    id obj = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
    return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}
