#pragma once

#include <huxerui/systemshare.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace huxerui::systemshare::detail {

struct FileSource {
  File file;
};

struct FileReferenceSource {
  FileReference file;
};

struct ImageSource {
  ImageAsset image;
};

struct BitmapSource {
  Bitmap bitmap;
  ImageEncodeOptions encode_options;
};

struct BytesSource {
  std::shared_ptr<const Bytes> bytes;
};

using AttachmentSource =
    std::variant<FileSource, FileReferenceSource, ImageSource, BitmapSource, BytesSource>;

struct AttachmentData {
  AttachmentSource source;
  ShareAttachmentMetadata metadata;
};

struct ValidatedAttachment {
  std::shared_ptr<const AttachmentData> data;
  std::string file_name;
  std::string mime_type;
  std::optional<std::uint64_t> known_size;
};

struct ValidatedContent {
  std::optional<std::string> title;
  std::optional<std::string> text;
  std::optional<Uri> url;
  std::vector<ValidatedAttachment> attachments;
};

struct StagedAttachment {
  std::string file_name;
  std::string mime_type;
  std::uint64_t size_bytes = 0;
  /// Present when backed by a staged local file (desktop/mobile backends).
  std::optional<File> staged_file;
  /// Present when backed by owned in-memory bytes (Web backend).
  std::shared_ptr<const Bytes> memory_bytes;
};

/// Owns the temporary staging directory created for a single share operation.
class StagingSession final {
public:
  explicit StagingSession(std::optional<File> session_directory);
  ~StagingSession();

  StagingSession(const StagingSession&) = delete;
  StagingSession& operator=(const StagingSession&) = delete;

  /// Marks this session to keep staged files on disk after destruction (e.g. Android/Windows
  /// where the receiving process may continue reading after ShareAsync returns Dispatched).
  /// Stale directories are reclaimed on subsequent share sessions.
  void RetainForExternalHandoff() noexcept { retain_on_destroy_ = true; }

  /// Immediately deletes the temporary directory and its files (used on iOS/macOS after completion
  /// or on preparation failure).
  void CleanupNow() noexcept;

  const std::optional<File>& Directory() const noexcept { return directory_; }

private:
  std::optional<File> directory_;
  bool retain_on_destroy_ = false;
};

struct PreparedShareRequest {
  std::optional<std::string> title;
  std::optional<std::string> text;
  std::optional<Uri> url;
  std::vector<StagedAttachment> attachments;
  ShareOptions options;
  std::shared_ptr<StagingSession> staging;
};

template <class T>
ShareResult<T> Failure(ShareErrorCode code, std::string message,
                       std::optional<IoError> io_error = std::nullopt) {
  return ShareResult<T>::Failure(ShareError{code, std::move(message), std::move(io_error)});
}

struct Access {
  static ShareAttachment MakeAttachment(std::shared_ptr<const AttachmentData> data);
  static const std::shared_ptr<const AttachmentData>& GetAttachmentData(
      const ShareAttachment& attachment) noexcept;
};

// Pure validation and normalization helpers (also covered directly by unit tests).
bool IsValidUtf8(std::string_view value) noexcept;
bool IsValidFileName(std::string_view name) noexcept;
std::optional<std::string> NormalizeMimeType(std::string_view mime_type);
std::string InferMimeTypeFromFileName(std::string_view file_name);
bool IsAllowedShareUri(const Uri& uri) noexcept;
std::string SanitizeFallbackFileName(std::string_view candidate, std::string_view fallback);
std::string MakeUniqueFileName(std::string_view desired, std::vector<std::string>& used_lower);
std::string CommonMimeType(const std::vector<StagedAttachment>& attachments);
ShareResult<ValidatedContent> ValidateShareContent(const ShareContent& content);
ShareResult<ShareOptions> ValidateShareOptions(const ShareOptions& options);
bool CapabilitiesSupportContent(const ShareCapabilities& caps, const ValidatedContent& content) noexcept;

class Backend {
public:
  virtual ~Backend() = default;

  virtual void Register(ApplicationContext&) {}
  virtual Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const = 0;
  virtual Task<ShareResult<bool>> CanShareAsync(const ValidatedContent& content) const;
  virtual bool UsesFileStaging() const noexcept { return true; }
  virtual Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner, PreparedShareRequest request) = 0;
};

using BackendFactory = std::function<std::shared_ptr<Backend>()>;

std::shared_ptr<Backend> CreateBackend();
void SetBackendFactoryForTesting(BackendFactory factory);

} // namespace huxerui::systemshare::detail
