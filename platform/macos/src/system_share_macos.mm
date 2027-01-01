#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include "../../../src/system_share_internal.h"

#include <huxerui/macos/platform_registry.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace huxerui::systemshare::detail {
namespace {

NSString* ToNSString(std::string_view value) {
  return [[NSString alloc] initWithBytes:value.data()
                                  length:value.size()
                                encoding:NSUTF8StringEncoding];
}

std::string FromNSString(NSString* value) {
  if (!value) return {};
  const char* utf8 = [value UTF8String];
  return utf8 ? std::string(utf8) : std::string{};
}

} // namespace
} // namespace huxerui::systemshare::detail

@interface HUXSystemShareMacDelegate
    : NSObject <NSSharingServicePickerDelegate, NSSharingServiceDelegate>

@property(nonatomic, copy, nullable) NSString* shareSubject;
@property(nonatomic, strong, nullable) NSSharingServicePicker* picker;

- (instancetype)initWithCompletion:
                    (huxerui::CallbackCompletion<
                        huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>>)completion
                           staging:(std::shared_ptr<huxerui::systemshare::detail::StagingSession>)staging
                           subject:(nullable NSString*)subject;
- (void)cancel;

@end

@implementation HUXSystemShareMacDelegate {
  std::optional<huxerui::CallbackCompletion<
      huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>>> completion_;
  std::shared_ptr<huxerui::systemshare::detail::StagingSession> staging_;
  std::atomic<bool> settled_;
  HUXSystemShareMacDelegate* selfRetain_;
}

- (instancetype)initWithCompletion:
                    (huxerui::CallbackCompletion<
                        huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>>)completion
                           staging:(std::shared_ptr<huxerui::systemshare::detail::StagingSession>)staging
                           subject:(nullable NSString*)subject {
  self = [super init];
  if (self) {
    completion_.emplace(std::move(completion));
    staging_ = std::move(staging);
    _shareSubject = [subject copy];
    settled_.store(false);
    selfRetain_ = self;
  }
  return self;
}

- (void)finishWithResult:
    (huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>)result {
  if (settled_.exchange(true)) return;
  if (staging_) {
    staging_->CleanupNow();
    staging_.reset();
  }
  self.picker.delegate = nil;
  self.picker = nil;
  completion_->Complete(std::move(result));
  selfRetain_ = nil;
}

- (void)cancel {
  if (settled_.exchange(true)) return;
  if (staging_) {
    staging_->CleanupNow();
    staging_.reset();
  }
  self.picker.delegate = nil;
  self.picker = nil;
  selfRetain_ = nil;
}

- (nullable id<NSSharingServiceDelegate>)sharingServicePicker:(NSSharingServicePicker*)picker
                                    delegateForSharingService:(NSSharingService*)sharingService {
  (void)picker;
  if (self.shareSubject.length > 0) {
    sharingService.subject = self.shareSubject;
  }
  return self;
}

- (void)sharingServicePicker:(NSSharingServicePicker*)picker
     didChooseSharingService:(nullable NSSharingService*)service {
  (void)picker;
  if (service == nil) {
    [self finishWithResult:huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>::Success(
                               huxerui::systemshare::ShareOutcome{
                                   .status = huxerui::systemshare::ShareStatus::Dismissed,
                                   .target_id = std::nullopt,
                               })];
  } else if (self.shareSubject.length > 0) {
    service.subject = self.shareSubject;
  }
}

- (void)sharingService:(NSSharingService*)sharingService didShareItems:(NSArray*)items {
  (void)items;
  std::optional<std::string> target;
  if (sharingService.title.length > 0) {
    target = huxerui::systemshare::detail::FromNSString(sharingService.title);
  }
  [self finishWithResult:huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>::Success(
                             huxerui::systemshare::ShareOutcome{
                                 .status = huxerui::systemshare::ShareStatus::Completed,
                                 .target_id = std::move(target),
                             })];
}

- (void)sharingService:(NSSharingService*)sharingService
     didFailToShareItems:(NSArray*)items
                   error:(NSError*)error {
  (void)sharingService;
  (void)items;
  if (error && [error.domain isEqualToString:NSCocoaErrorDomain] &&
      error.code == NSUserCancelledError) {
    [self finishWithResult:huxerui::systemshare::ShareResult<huxerui::systemshare::ShareOutcome>::Success(
                               huxerui::systemshare::ShareOutcome{
                                   .status = huxerui::systemshare::ShareStatus::Dismissed,
                                   .target_id = std::nullopt,
                               })];
    return;
  }
  const std::string msg =
      error ? huxerui::systemshare::detail::FromNSString(error.localizedDescription)
            : std::string("macOS sharing service failed");
  [self finishWithResult:huxerui::systemshare::detail::Failure<huxerui::systemshare::ShareOutcome>(
                             huxerui::systemshare::ShareErrorCode::PlatformFailure, msg)];
}

@end

namespace huxerui::systemshare::detail {
namespace {

NSRect ResolveAnchorRect(NSWindow* window, NSView* view, const std::optional<Rect>& anchor) {
  const NSRect bounds = view.bounds;
  if (anchor) {
    const CGFloat y = view.isFlipped ? anchor->y : (bounds.size.height - anchor->y - anchor->height);
    return NSMakeRect(anchor->x, y, anchor->width, anchor->height);
  }
  const NSPoint windowPoint = [window mouseLocationOutsideOfEventStream];
  const NSPoint viewPoint = [view convertPoint:windowPoint fromView:nil];
  if (NSPointInRect(viewPoint, bounds)) {
    return NSMakeRect(viewPoint.x, viewPoint.y, 1.0, 1.0);
  }
  return NSMakeRect(NSMidX(bounds), NSMidY(bounds), 1.0, 1.0);
}

class MacOsShareBackend final : public Backend {
public:
  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    ShareCapabilities caps;
    caps.can_share = true;
    caps.supports_text = true;
    caps.supports_url = true;
    caps.supports_files = true;
    caps.supports_multiple_files = true;
    caps.supports_mixed_content = true;
    caps.requires_user_activation = false;
    caps.reports_completion = true;
    caps.supports_anchor_rect = true;
    co_return ShareResult<ShareCapabilities>::Success(caps);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner,
                                             PreparedShareRequest request) override {
    NSWindow* window = nil;
    try {
      window = huxerui::macos::GetPlatformWindow(owner);
    } catch (const std::exception& ex) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable, ex.what());
    }
    if (!window || !window.contentView) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating macOS window is unavailable");
    }

    NSMutableArray* items = [NSMutableArray array];
    if (request.text) {
      NSString* text = ToNSString(*request.text);
      if (text) [items addObject:text];
    }
    if (request.url) {
      NSString* urlStr = ToNSString(request.url->ToString());
      NSURL* url = urlStr ? [NSURL URLWithString:urlStr] : nil;
      if (!url) {
        co_return Failure<ShareOutcome>(ShareErrorCode::InvalidContent,
                                        "Could not construct NSURL from ShareContent::url");
      }
      [items addObject:url];
    }
    for (const auto& attachment : request.attachments) {
      if (!attachment.staged_file) {
        co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                        "Missing staged file path for macOS share");
      }
      NSString* path = ToNSString(attachment.staged_file->Path());
      NSURL* fileUrl = path ? [NSURL fileURLWithPath:path] : nil;
      if (!fileUrl) {
        co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                        "Could not construct file NSURL for staged attachment");
      }
      [items addObject:fileUrl];
    }

    if (items.count == 0) {
      co_return Failure<ShareOutcome>(ShareErrorCode::InvalidContent,
                                      "No shareable items could be prepared");
    }

    NSString* subject = request.title ? ToNSString(*request.title) : nil;
    NSView* contentView = window.contentView;
    const NSRect anchorRect = ResolveAnchorRect(window, contentView, request.options.anchor_rect);
    auto staging = request.staging;

    co_return co_await AwaitCallback<ShareResult<ShareOutcome>>(
        [items, subject, contentView, anchorRect,
         staging = std::move(staging)](CallbackCompletion<ShareResult<ShareOutcome>> completion)
            -> std::function<void()> {
          HUXSystemShareMacDelegate* delegate =
              [[HUXSystemShareMacDelegate alloc] initWithCompletion:std::move(completion)
                                                            staging:staging
                                                            subject:subject];
          NSSharingServicePicker* picker = [[NSSharingServicePicker alloc] initWithItems:items];
          picker.delegate = delegate;
          delegate.picker = picker;
          [picker showRelativeToRect:anchorRect ofView:contentView preferredEdge:NSRectEdgeMinY];

          __weak HUXSystemShareMacDelegate* weakDelegate = delegate;
          return [weakDelegate] {
            HUXSystemShareMacDelegate* strong = weakDelegate;
            if (strong) {
              [strong cancel];
            }
          };
        });
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<MacOsShareBackend>();
}

} // namespace huxerui::systemshare::detail
