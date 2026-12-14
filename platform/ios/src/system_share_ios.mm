#import <Foundation/Foundation.h>
#import <LinkPresentation/LinkPresentation.h>
#import <UIKit/UIKit.h>

#include "../../../src/system_share_internal.h"

#include <huxerui/ios/platform_registry.h>

#include <atomic>
#include <memory>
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

UIViewController* TopMostPresenter(UIWindow* window) {
  UIViewController* current = window.rootViewController;
  while (current.presentedViewController && !current.presentedViewController.isBeingDismissed) {
    current = current.presentedViewController;
  }
  return current;
}

} // namespace
} // namespace huxerui::systemshare::detail

@interface HUXSystemShareItemSource : NSObject <UIActivityItemSource>
@property(nonatomic, strong) id item;
@property(nonatomic, copy, nullable) NSString* title;
@property(nonatomic, strong, nullable) NSURL* previewURL;
- (instancetype)initWithItem:(id)item
                       title:(nullable NSString*)title
                  previewURL:(nullable NSURL*)previewURL;
@end

@implementation HUXSystemShareItemSource

- (instancetype)initWithItem:(id)item
                       title:(nullable NSString*)title
                  previewURL:(nullable NSURL*)previewURL {
  self = [super init];
  if (self) {
    _item = item;
    _title = [title copy];
    _previewURL = previewURL;
  }
  return self;
}

- (id)activityViewControllerPlaceholderItem:(UIActivityViewController*)activityViewController {
  (void)activityViewController;
  return self.item;
}

- (nullable id)activityViewController:(UIActivityViewController*)activityViewController
                  itemForActivityType:(nullable UIActivityType)activityType {
  (void)activityViewController;
  (void)activityType;
  return self.item;
}

- (NSString*)activityViewController:(UIActivityViewController*)activityViewController
             subjectForActivityType:(nullable UIActivityType)activityType {
  (void)activityViewController;
  (void)activityType;
  return self.title ?: @"";
}

- (nullable LPLinkMetadata*)activityViewControllerLinkMetadata:
    (UIActivityViewController*)activityViewController {
  (void)activityViewController;
  if (!self.title && !self.previewURL) return nil;
  LPLinkMetadata* metadata = [[LPLinkMetadata alloc] init];
  if (self.title) metadata.title = self.title;
  if (self.previewURL) {
    metadata.originalURL = self.previewURL;
    metadata.URL = self.previewURL;
  }
  return metadata;
}

@end

namespace huxerui::systemshare::detail {
namespace {

class IosShareBackend final : public Backend {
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
    caps.supports_anchor_rect =
        ([UIDevice currentDevice].userInterfaceIdiom == UIUserInterfaceIdiomPad);
    co_return ShareResult<ShareCapabilities>::Success(caps);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner,
                                             PreparedShareRequest request) override {
    UIWindow* window = nil;
    try {
      window = huxerui::ios::GetPlatformWindow(owner);
    } catch (const std::exception& ex) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable, ex.what());
    }
    if (!window) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating iOS window is unavailable");
    }

    UIViewController* presenter = TopMostPresenter(window);
    if (!presenter || !presenter.view) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "No active UIViewController is available for sharing");
    }

    NSString* title = request.title ? ToNSString(*request.title) : nil;
    NSURL* shareUrl = nil;
    if (request.url) {
      NSString* urlStr = ToNSString(request.url->ToString());
      shareUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
      if (!shareUrl) {
        co_return Failure<ShareOutcome>(ShareErrorCode::InvalidContent,
                                        "Could not construct NSURL from ShareContent::url");
      }
    }

    NSMutableArray* items = [NSMutableArray array];
    bool metadata_attached = false;

    if (request.text) {
      NSString* text = ToNSString(*request.text);
      if (text) {
        if (title && !metadata_attached) {
          [items addObject:[[HUXSystemShareItemSource alloc] initWithItem:text
                                                                    title:title
                                                               previewURL:shareUrl]];
          metadata_attached = true;
        } else {
          [items addObject:text];
        }
      }
    }

    if (shareUrl) {
      if (title && !metadata_attached) {
        [items addObject:[[HUXSystemShareItemSource alloc] initWithItem:shareUrl
                                                                  title:title
                                                             previewURL:shareUrl]];
        metadata_attached = true;
      } else {
        [items addObject:shareUrl];
      }
    }

    for (const auto& attachment : request.attachments) {
      if (!attachment.staged_file) {
        co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                        "Missing staged file path for iOS share");
      }
      NSString* path = ToNSString(attachment.staged_file->Path());
      NSURL* fileUrl = path ? [NSURL fileURLWithPath:path] : nil;
      if (!fileUrl) {
        co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                        "Could not construct file NSURL for staged attachment");
      }
      if (title && !metadata_attached) {
        [items addObject:[[HUXSystemShareItemSource alloc] initWithItem:fileUrl
                                                                  title:title
                                                             previewURL:nil]];
        metadata_attached = true;
      } else {
        [items addObject:fileUrl];
      }
    }

    if (items.count == 0) {
      co_return Failure<ShareOutcome>(ShareErrorCode::InvalidContent,
                                      "No shareable items could be prepared");
    }

    auto staging = request.staging;
    const auto anchor = request.options.anchor_rect;

    co_return co_await AwaitCallback<ShareResult<ShareOutcome>>(
        [window, presenter, items, anchor,
         staging = std::move(staging)](CallbackCompletion<ShareResult<ShareOutcome>> completion)
            -> std::function<void()> {
          UIActivityViewController* controller =
              [[UIActivityViewController alloc] initWithActivityItems:items
                                                applicationActivities:nil];

          UIPopoverPresentationController* popover = controller.popoverPresentationController;
          if (popover) {
            popover.sourceView = presenter.view;
            if (anchor) {
              const CGRect windowRect =
                  CGRectMake(anchor->x, anchor->y, anchor->width, anchor->height);
              popover.sourceRect = [presenter.view convertRect:windowRect fromView:window];
              popover.permittedArrowDirections = UIPopoverArrowDirectionAny;
            } else {
              const CGRect safe = presenter.view.safeAreaLayoutGuide.layoutFrame;
              popover.sourceRect =
                  CGRectMake(CGRectGetMidX(safe), CGRectGetMidY(safe), 1.0, 1.0);
              popover.permittedArrowDirections = 0;
            }
          }

          auto settled = std::make_shared<std::atomic<bool>>(false);
          controller.completionWithItemsHandler =
              ^(UIActivityType _Nullable activityType, BOOL completed,
                NSArray* _Nullable returnedItems, NSError* _Nullable activityError) {
                (void)returnedItems;
                if (settled->exchange(true)) return;
                if (staging) staging->CleanupNow();

                if (activityError) {
                  if ([activityError.domain isEqualToString:NSCocoaErrorDomain] &&
                      activityError.code == NSUserCancelledError) {
                    completion.Complete(ShareResult<ShareOutcome>::Success(
                        ShareOutcome{.status = ShareStatus::Dismissed, .target_id = std::nullopt}));
                    return;
                  }
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure,
                      FromNSString(activityError.localizedDescription)));
                  return;
                }

                if (completed) {
                  std::optional<std::string> target;
                  if (activityType.length > 0) {
                    target = FromNSString(activityType);
                  }
                  completion.Complete(ShareResult<ShareOutcome>::Success(
                      ShareOutcome{.status = ShareStatus::Completed, .target_id = std::move(target)}));
                } else {
                  completion.Complete(ShareResult<ShareOutcome>::Success(
                      ShareOutcome{.status = ShareStatus::Dismissed, .target_id = std::nullopt}));
                }
              };

          [presenter presentViewController:controller animated:YES completion:nil];

          __weak UIActivityViewController* weakController = controller;
          return [weakController, settled, staging] {
            if (settled->exchange(true)) return;
            UIActivityViewController* strong = weakController;
            if (strong && strong.presentingViewController) {
              [strong dismissViewControllerAnimated:YES
                                         completion:^{
                                           if (staging) staging->CleanupNow();
                                         }];
            } else if (staging) {
              staging->CleanupNow();
            }
          };
        });
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<IosShareBackend>();
}

} // namespace huxerui::systemshare::detail
