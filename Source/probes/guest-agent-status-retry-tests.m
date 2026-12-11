// A busy guest's agent can drop or stall the stream while a command runs.
// Status polling must reconnect and keep polling the same process; an
// agent-reported error must still fail at once.
#import <Foundation/Foundation.h>
#import "VIMGuestAgent.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int failures;
#define CHECK(c, msg) do { if(!(c)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while(0)

// mode 0: drop the stream on the first two status polls, then report exit.
// mode 1: answer the first status poll with an agent error.
static void Serve(int listener, int mode, int *statusCalls) {
    int sent = 0;
    for(;;) {
        int fd = accept(listener, NULL, NULL);
        if(fd < 0) return;
        FILE *in = fdopen(dup(fd), "r");
        char *line = NULL; size_t cap = 0; ssize_t n;
        BOOL dropped = NO;
        while((n = getline(&line, &cap, in)) > 0) {
            char *json = line; if((unsigned char)json[0] == 0xff) json++;
            NSDictionary *req = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:json length:strlen(json)] options:0 error:nil];
            NSString *cmd = req[@"execute"]; NSDictionary *reply;
            if([cmd isEqual:@"guest-sync-delimited"]) {
                write(fd, "\xff", 1); reply = @{@"return": req[@"arguments"][@"id"]};
            } else if([cmd isEqual:@"guest-exec"]) {
                reply = @{@"return": @{@"pid": @42}};
            } else {
                (*statusCalls)++;
                if(mode == 1) reply = @{@"error": @{@"class": @"GenericError", @"desc": @"Invalid parameter 'pid'"}};
                else if(sent < 2) { sent++; dropped = YES; break; }
                else reply = @{@"return": @{@"exited": @YES, @"exitcode": @0, @"out-data": @"b2sK"}};
            }
            NSMutableData *d = [[NSJSONSerialization dataWithJSONObject:reply options:0 error:nil] mutableCopy];
            [d appendBytes:"\n" length:1]; write(fd, d.bytes, d.length);
        }
        free(line); fclose(in); close(fd);
        if(!dropped && mode == 1) return;
    }
}

static NSDictionary *Run(int mode, int *statusCalls, NSError **outError) {
    NSString *path = [NSString stringWithFormat:@"/tmp/vim-gas-%d-%d.sock", getpid(), mode];
    unlink(path.fileSystemRepresentation);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strlcpy(a.sun_path, path.fileSystemRepresentation, sizeof(a.sun_path));
    bind(listener, (struct sockaddr *)&a, sizeof(a)); listen(listener, 4);
    [NSThread detachNewThreadWithBlock:^{ Serve(listener, mode, statusCalls); }];
    VIMGuestAgent *agent = [[VIMGuestAgent alloc] initWithSocketPath:path];
    __block NSDictionary *result; __block NSError *error; __block BOOL done = NO;
    [agent connectWithCompletion:^(NSError *e) {
        if(e) { error = e; done = YES; return; }
        [agent runExecutable:@"/bin/echo" arguments:@[@"ok"] timeout:60 completion:^(NSDictionary *r, NSError *e2) {
            result = r; error = e2; done = YES;
        }];
    }];
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:30];
    while(!done && [limit timeIntervalSinceNow] > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:.05]];
    [agent close]; close(listener); unlink(path.fileSystemRepresentation);
    *outError = error; return result;
}

int main(void) {
    @autoreleasepool {
        int calls = 0; NSError *error;
        NSDictionary *r = Run(0, &calls, &error);
        CHECK(!error, "a dropped status stream must not fail the command");
        CHECK([[[NSString alloc] initWithData:r[@"stdout"] encoding:NSUTF8StringEncoding] isEqual:@"ok\n"], "stdout after reconnect");
        CHECK(calls == 3, "the same process is polled again after each drop");
        calls = 0; error = nil;
        r = Run(1, &calls, &error);
        CHECK(error && !r, "an agent error still fails");
        CHECK(calls == 1, "an agent error is not retried");
    }
    if(failures) return 1;
    puts("guest-agent status retry tests passed");
    return 0;
}
