// The model downloader on iOS, where running `curl` is not allowed: NSURLSession with the same rules as the desktop one
// (allow-listed first host, https-only redirects, HTTP errors fail). Size and SHA-256 are checked by the caller.
#import <Foundation/Foundation.h>

#include <chrono>

#include "deckhand/stems/model_install.hpp"

@interface DHModelDownload : NSObject <NSURLSessionDownloadDelegate>
@property(atomic) uint64_t received;
@property(nonatomic, copy) NSString* destination;
@property(nonatomic, copy) NSString* failure;
@property(nonatomic, strong) dispatch_semaphore_t done;
@end

@implementation DHModelDownload
- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))handler {
  if ([request.URL.scheme.lowercaseString isEqualToString:@"https"]) return handler(request);
  self.failure = @"redirected to a non-https address";
  handler(nil);
}
- (void)URLSession:(NSURLSession*)session
                 downloadTask:(NSURLSessionDownloadTask*)task
                 didWriteData:(int64_t)written
            totalBytesWritten:(int64_t)total
    totalBytesExpectedToWrite:(int64_t)expected {
  self.received = static_cast<uint64_t>(total);
}
- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didFinishDownloadingToURL:(NSURL*)location {
  const NSInteger status = [(NSHTTPURLResponse*)task.response statusCode];
  if (status != 200) {
    if (!self.failure) self.failure = [NSString stringWithFormat:@"the server answered %ld", static_cast<long>(status)];
    return;
  }
  NSError* e = nil;  // the file at `location` is gone when this method returns
  if (![NSFileManager.defaultManager moveItemAtURL:location toURL:[NSURL fileURLWithPath:self.destination] error:&e])
    self.failure = e.localizedDescription;
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
  if (error && !self.failure) self.failure = error.localizedDescription;
  dispatch_semaphore_signal(self.done);
}
@end

namespace deckhand::stems {

DownloadFn default_downloader() {
  return [](const std::string& url, const std::filesystem::path& dest, std::uint64_t,
            const std::function<void(std::uint64_t)>& bytes_cb, const std::atomic<bool>* cancel, std::string* error) -> bool {
    const auto fail = [error](const std::string& m) {
      if (error) *error = m;
      return false;
    };
    @autoreleasepool {
      if (!url_host_allowed(url)) return fail("download host not allowed");
      NSURL* from = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
      if (!from) return fail("bad address");
      std::error_code ec;
      std::filesystem::remove(dest, ec);
      DHModelDownload* state = [DHModelDownload new];
      state.destination = [NSString stringWithUTF8String:dest.c_str()];
      state.done = dispatch_semaphore_create(0);
      NSURLSessionConfiguration* config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
      config.TLSMinimumSupportedProtocolVersion = tls_protocol_version_TLSv12;
      config.timeoutIntervalForRequest = 30;
      NSURLSession* session = [NSURLSession sessionWithConfiguration:config delegate:state delegateQueue:nil];
      NSURLSessionDownloadTask* task = [session downloadTaskWithURL:from];
      [task resume];
      bool cancelled = false;
      while (dispatch_semaphore_wait(state.done, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) != 0) {
        if (bytes_cb) bytes_cb(state.received);
        if (!cancelled && cancel && cancel->load()) {
          cancelled = true;
          [task cancel];
        }
      }
      [session finishTasksAndInvalidate];
      if (cancelled) {
        std::filesystem::remove(dest, ec);
        return fail("cancelled");
      }
      if (state.failure) return fail(state.failure.UTF8String);
      if (bytes_cb) bytes_cb(state.received);
      return true;
    }
  };
}

}  // namespace deckhand::stems
