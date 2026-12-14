#pragma once

/// @file
/// @brief Cross-platform native system share sheet for HuxerUI applications.
///
/// Include <huxerui/systemshare.h> and link HuxerUI::SystemShare, or use `import SystemShare;` with mcpp.
/// Register Install() once in AppOptions::application_hooks before acquiring ShareService with UseService().
/// Launch asynchronous operations through TaskScope from UI events or committed Lifecycle setup on the
/// application thread.
///
/// iOS, Android, macOS, Windows, and Web provide native share backends subject to host and runtime
/// environment constraints (such as secure context and transient user activation on Web). Linux currently
/// reports unavailable capabilities and Unsupported operations because xdg-desktop-portal has no standard
/// cross-desktop share sheet.
///
/// User dismissal of the native share sheet is reported as ShareStatus::Dismissed on a successful
/// ShareResult<ShareOutcome>, never as a ShareError. Canceling the owning Task suppresses result delivery
/// under the SDK TaskScope contract without guaranteeing rollback of an external handoff.

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/bitmap.h>
#include <huxerui/data.h>
#include <huxerui/file.h>
#include <huxerui/geometry.h>
#include <huxerui/resource.h>
#include <huxerui/task.h>
#include <huxerui/window.h>

namespace huxerui::systemshare {

namespace detail {
struct Access;
}

/// Maximum number of attachments accepted in a single share request.
inline constexpr std::size_t kMaxAttachmentCount = 64;

/// Maximum combined attachment size in bytes (256 MiB) staged or buffered for a single share request.
inline constexpr std::size_t kMaxTotalAttachmentBytes = 256ULL * 1024ULL * 1024ULL;

/// @brief Portable failure categories for system share queries and presentations.
///
/// User dismissal of the native share UI is represented by ShareStatus::Dismissed on a successful result.
/// Task cancellation suppresses result delivery; neither is reported as a ShareErrorCode.
enum class ShareErrorCode {
  /// The platform, runtime environment (such as a non-HTTPS Web context or a Linux desktop without a
  /// system share portal), or requested content combination is not supported.
  Unsupported,
  /// The originating window has closed or detached, the application is retiring, or required host
  /// integration is unavailable.
  Unavailable,
  /// Another system share presentation is already active on this service.
  Busy,
  /// The platform requires an active transient user gesture to open the share UI (such as Web
  /// `NotAllowedError` when user activation has expired).
  UserActivationRequired,
  /// The request payload or options are malformed: empty content, directory entry, invalid UTF-8 or
  /// embedded NUL, invalid filename or MIME syntax, non-HTTP(S) URI, invalid anchor rectangle, or
  /// attachment count/size exceeding library limits.
  InvalidContent,
  /// Reading a source File or FileReference, or staging a temporary file for handoff, failed.
  ReadFailed,
  /// Encoding an in-memory Bitmap into PNG or JPEG failed.
  EncodeFailed,
  /// The operating system's share service reported a failure without a more specific portable category.
  PlatformFailure,
};

/// @brief A system share failure with a portable category and diagnostic details.
struct ShareError {
  /// Portable error category suitable for programmatic branching.
  ShareErrorCode code = ShareErrorCode::PlatformFailure;
  /// Human-readable diagnostic text; do not parse it as a stable machine-readable identifier.
  std::string message;
  /// Underlying HuxerUI I/O error when reading or staging a File or FileReference failed.
  std::optional<IoError> io_error{};
};

/// @brief Either an owned success value or a ShareError.
///
/// Follows the SDK Result contract. Check Succeeded() before calling Value(), operator->(), or Error();
/// reading the wrong branch throws std::logic_error. Use `std::move(result).Value()` to transfer ownership.
/// User dismissal produces a successful ShareResult<ShareOutcome> with ShareStatus::Dismissed.
/// A canceled Task delivers no result.
/// @tparam T Owned success payload type, or void when success carries no value.
template <class T> using ShareResult = Result<T, ShareError>;

/// @brief A snapshot of native system share capabilities on the current host and runtime context.
///
/// Obtain through ShareService::QueryCapabilitiesAsync(). Modifying a copy does not affect the backend.
/// Capabilities reflect current host availability, not a guarantee that every file extension, MIME type,
/// or destination application accepts a given payload. Use ShareService::CanShareAsync() to pre-check a
/// specific ShareContent value.
/// @see ShareService::QueryCapabilitiesAsync(), ShareService::CanShareAsync()
struct ShareCapabilities {
  /// True when any native system share presentation is available on this host.
  bool can_share = false;
  /// True when plain UTF-8 text (and optional title/subject) can be shared.
  bool supports_text = false;
  /// True when an absolute HTTP or HTTPS URL can be shared.
  bool supports_url = false;
  /// True when file, image, or byte attachments can be shared.
  bool supports_files = false;
  /// True when more than one attachment can be shared in a single request.
  bool supports_multiple_files = false;
  /// True when text or a URL can be combined with attachments in a single request.
  bool supports_mixed_content = false;
  /// True when presentation requires direct invocation during a transient user gesture (true on Web).
  bool requires_user_activation = false;
  /// True when the platform reliably distinguishes ShareStatus::Completed from ShareStatus::Dismissed
  /// (true on iOS, macOS, and Web; false on Android and Windows, which report ShareStatus::Dispatched).
  bool reports_completion = false;
  /// True when ShareOptions::anchor_rect positions a popover presentation (true on iPadOS and macOS).
  bool supports_anchor_rect = false;

  bool operator==(const ShareCapabilities&) const = default;
};

/// @brief Optional filename and MIME-type overrides for a ShareAttachment.
///
/// Fields are validated when passed to ShareService::CanShareAsync() or ShareService::ShareAsync(), not
/// when this aggregate is constructed.
struct ShareAttachmentMetadata {
  /// Optional UTF-8 basename without path separators, ".", "..", control characters, or NUL, up to 255 bytes.
  /// When unset, derived from the source File or FileReference name, or defaulted by image format
  /// ("image.png" or "image.jpg").
  std::optional<std::string> file_name;
  /// Optional parameter-free MIME type such as "application/pdf" or "image/png" (normalized to lowercase).
  /// When unset, derived from FileReference::ContentType(), ImageAsset format, or the resolved filename
  /// extension, falling back to "application/octet-stream".
  std::optional<std::string> mime_type;

  bool operator==(const ShareAttachmentMetadata&) const = default;
};

/// @brief Copyable, shared-ownership descriptor of one file, image, or byte payload to share.
///
/// Copies share the underlying source representation in O(1) time without duplicating file bytes or pixels.
/// A default-constructed attachment has no source and is rejected as ShareErrorCode::InvalidContent if
/// included in ShareContent::attachments. Source accessibility, entry kind, metadata syntax, and combined
/// size limits are checked when ShareService::CanShareAsync() or ShareService::ShareAsync() executes.
///
/// @code{.cpp}
/// using namespace huxerui;
/// using namespace huxerui::systemshare;
///
/// ShareContent BuildExportShare(FileReference pdf, Bitmap preview) {
///   return ShareContent{
///       .title = "Quarterly Report",
///       .attachments = {
///           ShareAttachment::FromFileReference(std::move(pdf)),
///           ShareAttachment::FromBitmap(
///               std::move(preview),
///               ImageEncodeOptions{.format = ImageFormat::Png},
///               ShareAttachmentMetadata{.file_name = "cover.png"}),
///       },
///   };
/// }
/// @endcode
/// @see ShareContent, ShareAttachmentMetadata
class ShareAttachment final {
public:
  /// @brief Constructs an empty attachment with no source payload.
  ShareAttachment() = default;

  /// @brief Creates an attachment backed by an existing ordinary local file.
  ///
  /// The file is not read until ShareService::ShareAsync() runs. Directories and non-ordinary entries are
  /// rejected with ShareErrorCode::InvalidContent. The source file is never moved or deleted; desktop and
  /// mobile backends copy it into a temporary staging directory so receiving applications see an immutable
  /// snapshot.
  /// @param file Local file path value. Keep the source readable until ShareAsync() completes.
  /// @param metadata Optional filename and MIME-type overrides.
  /// @return A share attachment descriptor retaining the path value and metadata.
  static ShareAttachment FromFile(File file, ShareAttachmentMetadata metadata = {});

  /// @brief Creates an attachment backed by a retained HuxerUI FileReference capability.
  ///
  /// The returned attachment retains the reference's access capability through staging. Directories are
  /// rejected with ShareErrorCode::InvalidContent. On Web, reading an asynchronous FileReference during
  /// ShareAsync() may consume the transient user-activation window; for large files, read bytes ahead of
  /// time and pass them via FromBytes() inside the click handler.
  /// @param file Retained ordinary file reference, such as one returned by FilePicker or MediaLibrary.
  /// @param metadata Optional filename and MIME-type overrides. When unset, FileReference::Name() and
  /// FileReference::ContentType() are consulted automatically.
  /// @return A share attachment descriptor retaining the file capability and metadata.
  static ShareAttachment FromFileReference(FileReference file, ShareAttachmentMetadata metadata = {});

  /// @brief Creates an attachment from an already-encoded PNG or JPEG ImageAsset without re-encoding.
  ///
  /// Missing or empty ImageAsset values are rejected with ShareErrorCode::InvalidContent when validated.
  /// @param image Immutable encoded raster image asset.
  /// @param metadata Optional filename and MIME-type overrides. Defaults to "image.png"/"image/png" or
  /// "image.jpg"/"image/jpeg" according to ImageAsset::Format().
  /// @return A share attachment descriptor sharing the encoded image storage.
  static ShareAttachment FromImage(ImageAsset image, ShareAttachmentMetadata metadata = {});

  /// @brief Creates an attachment from an in-memory Bitmap, encoded lazily when shared.
  ///
  /// Missing Bitmaps or invalid encode options (such as JPEG quality outside [0, 100]) are rejected with
  /// ShareErrorCode::InvalidContent. Encoding runs during ShareService::ShareAsync() using
  /// Bitmap::EncodeAsync(); encoding failures report ShareErrorCode::EncodeFailed. On Web, prefer encoding
  /// beforehand and passing ImageAsset::FromEncoded() via FromImage() so user activation is not lost.
  /// @param bitmap Source RGBA8 bitmap with valid pixels.
  /// @param encode_options Target raster format (PNG by default) and JPEG quality/background settings.
  /// @param metadata Optional filename and MIME-type overrides.
  /// @return A share attachment descriptor retaining the bitmap and encode settings.
  static ShareAttachment FromBitmap(Bitmap bitmap, ImageEncodeOptions encode_options = {},
                                    ShareAttachmentMetadata metadata = {});

  /// @brief Creates an attachment from owned in-memory bytes exposed as a named virtual file.
  ///
  /// Suitable for sharing dynamically generated text, JSON, CSV, or document bytes without manually
  /// creating and cleaning up temporary files.
  /// @param bytes Owned binary payload retained in shared immutable storage.
  /// @param file_name Required valid UTF-8 basename (such as "report.csv") used to name the shared file.
  /// @param mime_type Optional parameter-free MIME type; empty infers the type from file_name.
  /// @return A share attachment descriptor retaining the byte payload and metadata.
  static ShareAttachment FromBytes(Bytes bytes, std::string file_name, std::string mime_type = {});

  /// @brief Reports whether this descriptor holds a source payload.
  /// @return True when created by one of the static factory methods; false for a default-constructed value.
  /// This check does not inspect disk files or validate metadata syntax.
  bool HasValue() const noexcept;

  /// @brief Returns the explicit or derived filename known without performing I/O.
  /// @return The override from ShareAttachmentMetadata::file_name, or a name derived from the source
  /// (such as File::Name(), FileReference::Name(), or "image.png"), or std::nullopt when unknown or empty.
  std::optional<std::string> SuggestedFileName() const;

  /// @brief Returns the explicit or derived MIME type known without performing I/O.
  /// @return A normalized lowercase MIME type when valid and known, or std::nullopt when empty or invalid.
  std::optional<std::string> SuggestedMimeType() const;

private:
  struct Impl;
  explicit ShareAttachment(std::shared_ptr<const Impl> impl);
  std::shared_ptr<const Impl> impl_;
  friend struct detail::Access;
};

/// @brief Content payload for one native system share request.
///
/// At least one of non-empty text, url, or non-empty attachments must be provided; supplying only title
/// returns ShareErrorCode::InvalidContent. Portable URL sharing accepts absolute HTTP and HTTPS URIs with
/// a non-empty authority. Attachments are limited to kMaxAttachmentCount entries and
/// kMaxTotalAttachmentBytes combined bytes.
/// @see ShareAttachment, ShareOptions, ShareService::ShareAsync()
struct ShareContent {
  /// Optional title or subject (used for email subject, Windows DataPackage title, Web share title,
  /// Android Intent.EXTRA_SUBJECT/EXTRA_TITLE, and iOS LPLinkMetadata preview title).
  std::optional<std::string> title;
  /// Optional plain UTF-8 message body. Must not contain invalid UTF-8 or embedded NUL characters.
  std::optional<std::string> text;
  /// Optional absolute HTTP or HTTPS URI with a non-empty authority.
  std::optional<Uri> url;
  /// Optional ordered list of file, image, or byte attachments.
  std::vector<ShareAttachment> attachments;
};

/// @brief Presentation hints for the native system share UI.
///
/// Options are validated by ShareService::ShareAsync(). Unsupported hints on a given platform are ignored
/// rather than failing the request.
struct ShareOptions {
  /// Optional popover anchor rectangle in owner window logical coordinates (top-left origin).
  /// Used on iPadOS (UIPopoverPresentationController) and macOS (NSSharingServicePicker). When supplied,
  /// all components must be finite and width and height must be positive. When omitted, iPadOS anchors to
  /// the safe-area center and macOS anchors to the cursor position or window center.
  std::optional<Rect> anchor_rect;
  /// Optional UTF-8 title displayed by Android's Intent.createChooser sheet. Ignored on other platforms.
  std::optional<std::string> chooser_title;
};

/// @brief Strongest completion status observable by the current platform after presenting the share UI.
enum class ShareStatus {
  /// The platform confirmed that the user selected a target and completed the share flow
  /// (iOS, macOS, and Web).
  Completed,
  /// The platform confirmed that the user dismissed or canceled the share UI before completion
  /// (iOS, macOS, and Web).
  Dismissed,
  /// The platform presented the share UI and handed off the content, but cannot reliably observe whether
  /// the receiving application completed sending (Android and Windows).
  Dispatched,
};

/// @brief Observable result returned when a native share presentation finishes.
struct ShareOutcome {
  /// Strongest completion status reported by the platform.
  ShareStatus status = ShareStatus::Dispatched;
  /// Best-effort platform target identifier intended only for diagnostics or telemetry (for example,
  /// UIActivityType on iOS, flattened ComponentName on Android API 22+, or NSSharingService title on macOS).
  /// Absent when the platform does not expose the chosen target or when dismissed. Do not branch portable
  /// application logic on its format or presence.
  std::optional<std::string> target_id;

  bool operator==(const ShareOutcome&) const = default;
};

/// @brief Application service for invoking the operating system's native share sheet.
///
/// Register Install() once in AppOptions::application_hooks, then acquire this service with
/// UseService<ShareService>(). Create and await returned Tasks on the application thread inside a HuxerUI
/// TaskScope, typically from a UI event callback.
///
/// Only one share presentation may be active at a time; overlapping calls to ShareAsync() return
/// ShareErrorCode::Busy. Canceling an awaited Task suppresses result delivery and requests UI dismissal
/// where supported (such as iOS), but cannot undo content already handed to an external application.
///
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/systemshare.h>
///
/// using namespace huxerui;
/// using namespace huxerui::systemshare;
///
/// [[huxerui::composable]]
/// View ShareLinkButton(std::string title, Uri url) {
///   const auto share = UseService<ShareService>();
///   const auto window = UseWindow();
///   const auto tasks = UseTaskScope();
///   const auto status = UseState(std::string{});
///
///   return Column {
///     Button("Share").OnClick([share, window, tasks, status, title, url] {
///       tasks.Launch([share, window, status, title, url]() -> Task<void> {
///         auto result = co_await share->ShareAsync(window, {
///             .title = title,
///             .url = url,
///         });
///         if (!result.Succeeded()) {
///           status = result.Error().message;
///         } else if (result->status == ShareStatus::Dismissed) {
///           status = "Share dismissed.";
///         } else {
///           status = "Shared.";
///         }
///       });
///     }),
///     Text(status),
///   };
/// }
/// @endcode
/// @see Install(), ShareCapabilities, ShareContent, ShareOutcome
class ShareService final {
public:
  /// @brief Queries native system share capabilities on the current host without presenting UI.
  ///
  /// Does not require a window, permission prompt, or user gesture. On Web, reflects secure context and
  /// `navigator.share` / `navigator.canShare` availability. On Linux, reports all flags false.
  /// @return A lazy Task yielding a ShareCapabilities snapshot on success, or ShareError on failure.
  /// @pre Call and await on the application thread after Install() has run.
  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const;

  /// @brief Pre-checks whether this host accepts a specific ShareContent payload without presenting UI.
  ///
  /// Validates content syntax and metadata limits first, returning ShareErrorCode::InvalidContent for
  /// malformed inputs rather than false. For valid content, consults host capabilities (and
  /// `navigator.canShare()` on Web, which checks browser filename/MIME restrictions) without reading full
  /// file contents or consuming user activation.
  /// @param content Candidate share payload to validate and probe.
  /// @return A lazy Task yielding true if the host accepts the content shape, false if the payload is
  /// valid but unsupported on this host, or ShareError (including InvalidContent or Unavailable).
  /// @pre Call and await on the application thread after Install() has run.
  Task<ShareResult<bool>> CanShareAsync(ShareContent content) const;

  /// @brief Presents the operating system's native share sheet anchored to owner.
  ///
  /// Validates options and content, checks host capability, stages any local files, FileReferences,
  /// images, or bitmaps as needed by the backend, and opens the platform share UI. Desktop and mobile
  /// backends stage immutable snapshots under the application's cache directory; iOS and macOS remove
  /// staged files immediately on completion or dismissal, while Android and Windows retain them briefly
  /// for asynchronous reads by receiving applications and reclaim expired sessions automatically.
  ///
  /// On Web, invoke directly from a user interaction callback so transient user activation reaches
  /// `navigator.share()`. Pre-encode Bitmaps via Bitmap::EncodeAsync() into ImageAsset or pre-read large
  /// FileReferences into Bytes before the click when sharing large attachments on Web.
  /// @param owner Originating open window used to host or anchor the native share sheet.
  /// @param content Text, HTTP(S) URL, and/or attachments to share.
  /// @param options Optional presentation hints (popover anchor_rect on iPadOS/macOS, chooser_title on Android).
  /// @return A lazy Task yielding ShareOutcome on presentation completion or dismissal, or ShareError on
  /// validation, I/O, encoding, user-activation, availability, busy, or platform failure.
  /// @pre Call and await on the application thread inside a TaskScope while owner is open.
  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner, ShareContent content,
                                             ShareOptions options = {}) const;

private:
  struct Impl;
  explicit ShareService(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
  friend void Install(ApplicationContext& context);
};

/// @brief Registers ShareService and its platform integration for the lifetime of the HuxerUI application.
///
/// Add this hook once to AppOptions::application_hooks. Installation does not present UI, touch disk, or
/// trigger permission prompts.
/// @param context Application initialization context supplied by HuxerUI during startup.
/// @pre Register once in AppOptions::application_hooks; do not invoke during ordinary composition.
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/systemshare.h>
///
/// using namespace huxerui;
///
/// View App() {
///   return Text("SystemShare");
/// }
///
/// const Application application{
///     App,
///     {.application_hooks = {systemshare::Install}},
/// };
/// @endcode
void Install(ApplicationContext& context);

} // namespace huxerui::systemshare
