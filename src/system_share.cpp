#include "system_share_internal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <utility>

namespace huxerui::systemshare {

struct ShareAttachment::Impl {
  std::shared_ptr<const detail::AttachmentData> data;
};

namespace detail {
namespace {

constexpr std::size_t kCopyChunkSize = 256 * 1024;
constexpr auto kStagingRetentionTtl = std::chrono::hours(24);
constexpr std::string_view kStagingRootName = "huxerui-systemshare";
constexpr std::string_view kSessionPrefix = "session-";

std::atomic<std::uint64_t> g_session_counter{0};

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const unsigned char ch : text) {
    out.push_back(static_cast<char>(std::tolower(ch)));
  }
  return out;
}

bool IsMimeTokenChar(unsigned char ch) noexcept {
  if (std::isalnum(ch)) return true;
  switch (ch) {
    case '!':
    case '#':
    case '$':
    case '&':
    case '-':
    case '^':
    case '_':
    case '.':
    case '+':
      return true;
    default:
      return false;
  }
}

std::string DefaultFileNameForImageFormat(ImageFormat format) {
  return format == ImageFormat::Jpeg ? "image.jpg" : "image.png";
}

std::string DefaultMimeForImageFormat(ImageFormat format) {
  return format == ImageFormat::Jpeg ? "image/jpeg" : "image/png";
}

std::optional<std::string> DeriveFileNameWithoutIo(const AttachmentData& data) {
  if (data.metadata.file_name && !data.metadata.file_name->empty()) {
    return *data.metadata.file_name;
  }
  if (const auto* file = std::get_if<FileSource>(&data.source)) {
    auto name = file->file.Name();
    if (!name.empty()) return name;
    return std::nullopt;
  }
  if (const auto* ref = std::get_if<FileReferenceSource>(&data.source)) {
    auto name = ref->file.Name();
    if (!name.empty()) return name;
    return std::nullopt;
  }
  if (const auto* image = std::get_if<ImageSource>(&data.source)) {
    if (!image->image.HasValue()) return std::nullopt;
    return DefaultFileNameForImageFormat(image->image.Format());
  }
  if (const auto* bitmap = std::get_if<BitmapSource>(&data.source)) {
    if (!bitmap->bitmap.HasValue()) return std::nullopt;
    return DefaultFileNameForImageFormat(bitmap->encode_options.format);
  }
  return std::nullopt;
}

std::optional<std::string> DeriveMimeTypeWithoutIo(const AttachmentData& data,
                                                   std::optional<std::string_view> file_name) {
  if (data.metadata.mime_type && !data.metadata.mime_type->empty()) {
    return NormalizeMimeType(*data.metadata.mime_type);
  }
  if (const auto* ref = std::get_if<FileReferenceSource>(&data.source)) {
    if (const auto ct = ref->file.ContentType(); ct && !ct->empty()) {
      if (auto normalized = NormalizeMimeType(*ct)) {
        return normalized;
      }
    }
  }
  if (const auto* image = std::get_if<ImageSource>(&data.source)) {
    if (image->image.HasValue()) {
      return DefaultMimeForImageFormat(image->image.Format());
    }
    return std::nullopt;
  }
  if (const auto* bitmap = std::get_if<BitmapSource>(&data.source)) {
    if (bitmap->bitmap.HasValue()) {
      return DefaultMimeForImageFormat(bitmap->encode_options.format);
    }
    return std::nullopt;
  }
  if (file_name && !file_name->empty()) {
    return InferMimeTypeFromFileName(*file_name);
  }
  return std::string("application/octet-stream");
}

void PruneExpiredStagingDirectories(const File& root) noexcept {
  try {
    auto children = root.ListChildren();
    if (!children.Succeeded()) return;
    const auto now = std::chrono::system_clock::now();
    for (const auto& entry : children.Value()) {
      const auto name = entry.Name();
      if (!name.starts_with(kSessionPrefix)) continue;
      auto stat = entry.Stat();
      if (!stat.Succeeded() || stat->type != FileType::Directory) continue;
      if (stat->modified_at && now > *stat->modified_at &&
          (now - *stat->modified_at) >= kStagingRetentionTtl) {
        (void)entry.DeleteRecursively();
      }
    }
  } catch (...) {
  }
}

Task<ShareResult<File>> CreateStagingSessionDirectory() {
  std::optional<AppDirectories> dirs;
  try {
    dirs = UseApplication().Directories();
  } catch (const std::exception& ex) {
    co_return Failure<File>(ShareErrorCode::Unavailable,
                            std::string("Application storage directories are unavailable: ") + ex.what());
  }
  const File root = dirs->cache_directory.Child(kStagingRootName);
  if (!co_await root.CreateDirectoriesAsync()) {
    co_return Failure<File>(ShareErrorCode::ReadFailed, "Could not create system share cache directory");
  }
  PruneExpiredStagingDirectories(root);

  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const auto seq = g_session_counter.fetch_add(1, std::memory_order_relaxed) + 1;
  const File session_dir = root.Child(std::string(kSessionPrefix) + std::to_string(now_ms) + "-" +
                                      std::to_string(seq));
  if (!co_await session_dir.CreateDirectoriesAsync()) {
    co_return Failure<File>(ShareErrorCode::ReadFailed, "Could not create temporary share session directory");
  }
  co_return ShareResult<File>::Success(session_dir);
}

template <class SourceT>
Task<ShareResult<std::uint64_t>> StreamToStagedFile(const SourceT& source, const File& destination,
                                                    std::uint64_t remaining_budget) {
  auto in_res = co_await source.OpenReadAsync();
  if (!in_res.Succeeded()) {
    co_return Failure<std::uint64_t>(ShareErrorCode::ReadFailed, "Could not open share attachment for reading",
                                     std::move(in_res).Error());
  }
  auto out_res = co_await destination.OpenWriteAsync(FileWriteMode::Truncate);
  if (!out_res.Succeeded()) {
    co_return Failure<std::uint64_t>(ShareErrorCode::ReadFailed, "Could not open temporary staging file",
                                     std::move(out_res).Error());
  }
  auto reader = std::move(in_res).Value();
  auto writer = std::move(out_res).Value();
  std::uint64_t written = 0;

  for (;;) {
    auto next = co_await reader.ReadAsync(kCopyChunkSize);
    if (!next.Succeeded()) {
      (void)co_await writer.CloseAsync();
      co_return Failure<std::uint64_t>(ShareErrorCode::ReadFailed, "Could not read share attachment",
                                       std::move(next).Error());
    }
    const auto& chunk = next.Value();
    if (chunk.empty()) {
      break;
    }
    if (chunk.size() > remaining_budget - written) {
      (void)co_await writer.CloseAsync();
      co_return Failure<std::uint64_t>(ShareErrorCode::InvalidContent,
                                       "Combined share attachments exceed the 256 MiB limit");
    }
    auto write_res = co_await writer.WriteAsync(chunk);
    if (!write_res.Succeeded()) {
      (void)co_await writer.CloseAsync();
      co_return Failure<std::uint64_t>(ShareErrorCode::ReadFailed, "Could not write temporary staging file",
                                       std::move(write_res).Error());
    }
    written += chunk.size();
  }

  auto close_res = co_await writer.CloseAsync();
  if (!close_res.Succeeded()) {
    co_return Failure<std::uint64_t>(ShareErrorCode::ReadFailed, "Could not finalize temporary staging file",
                                     std::move(close_res).Error());
  }
  co_return ShareResult<std::uint64_t>::Success(written);
}

template <class SourceT>
Task<ShareResult<std::shared_ptr<const Bytes>>> StreamToMemory(const SourceT& source,
                                                               std::uint64_t remaining_budget) {
  auto in_res = co_await source.OpenReadAsync();
  if (!in_res.Succeeded()) {
    co_return Failure<std::shared_ptr<const Bytes>>(
        ShareErrorCode::ReadFailed, "Could not open share attachment for reading", std::move(in_res).Error());
  }
  auto reader = std::move(in_res).Value();
  auto buffer = std::make_shared<Bytes>();

  for (;;) {
    auto next = co_await reader.ReadAsync(kCopyChunkSize);
    if (!next.Succeeded()) {
      co_return Failure<std::shared_ptr<const Bytes>>(
          ShareErrorCode::ReadFailed, "Could not read share attachment", std::move(next).Error());
    }
    const auto& chunk = next.Value();
    if (chunk.empty()) {
      break;
    }
    if (chunk.size() > remaining_budget - buffer->size()) {
      co_return Failure<std::shared_ptr<const Bytes>>(
          ShareErrorCode::InvalidContent, "Combined share attachments exceed the 256 MiB limit");
    }
    buffer->insert(buffer->end(), chunk.begin(), chunk.end());
  }
  co_return ShareResult<std::shared_ptr<const Bytes>>::Success(std::move(buffer));
}

Task<ShareResult<PreparedShareRequest>> PrepareShareRequest(ValidatedContent content, ShareOptions options,
                                                            bool use_file_staging) {
  PreparedShareRequest prepared;
  prepared.title = std::move(content.title);
  prepared.text = std::move(content.text);
  prepared.url = std::move(content.url);
  prepared.options = std::move(options);

  if (content.attachments.empty()) {
    prepared.staging = std::make_shared<StagingSession>(std::nullopt);
    co_return ShareResult<PreparedShareRequest>::Success(std::move(prepared));
  }

  std::optional<File> session_dir;
  if (use_file_staging) {
    auto dir_res = co_await CreateStagingSessionDirectory();
    if (!dir_res.Succeeded()) {
      co_return ShareResult<PreparedShareRequest>::Failure(std::move(dir_res).Error());
    }
    session_dir = std::move(dir_res).Value();
  }
  prepared.staging = std::make_shared<StagingSession>(session_dir);

  std::uint64_t total_bytes = 0;
  std::vector<std::string> used_names_lower;
  prepared.attachments.reserve(content.attachments.size());

  for (const auto& item : content.attachments) {
    const std::string unique_name = MakeUniqueFileName(item.file_name, used_names_lower);
    const std::uint64_t remaining = kMaxTotalAttachmentBytes - total_bytes;

    StagedAttachment staged;
    staged.file_name = unique_name;
    staged.mime_type = item.mime_type;

    if (const auto* file_src = std::get_if<FileSource>(&item.data->source)) {
      auto stat = co_await file_src->file.StatAsync();
      if (!stat.Succeeded()) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::ReadFailed,
                                                "Could not access share attachment file",
                                                std::move(stat).Error());
      }
      if (stat->type != FileType::File) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Share attachments must be ordinary files, not directories");
      }
      if (stat->size > remaining) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Combined share attachments exceed the 256 MiB limit");
      }

      if (use_file_staging) {
        const File dest = session_dir->Child(unique_name);
        auto copied = co_await StreamToStagedFile(file_src->file, dest, remaining);
        if (!copied.Succeeded()) {
          co_return ShareResult<PreparedShareRequest>::Failure(std::move(copied).Error());
        }
        staged.size_bytes = copied.Value();
        staged.staged_file = dest;
      } else {
        auto mem = co_await StreamToMemory(file_src->file, remaining);
        if (!mem.Succeeded()) {
          co_return ShareResult<PreparedShareRequest>::Failure(std::move(mem).Error());
        }
        staged.size_bytes = mem.Value()->size();
        staged.memory_bytes = std::move(mem).Value();
      }
    } else if (const auto* ref_src = std::get_if<FileReferenceSource>(&item.data->source)) {
      if (ref_src->file.Type() != FileType::File) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Share FileReference attachments must be ordinary files");
      }
      if (use_file_staging) {
        const File dest = session_dir->Child(unique_name);
        auto copied = co_await StreamToStagedFile(ref_src->file, dest, remaining);
        if (!copied.Succeeded()) {
          co_return ShareResult<PreparedShareRequest>::Failure(std::move(copied).Error());
        }
        staged.size_bytes = copied.Value();
        staged.staged_file = dest;
      } else {
        auto mem = co_await StreamToMemory(ref_src->file, remaining);
        if (!mem.Succeeded()) {
          co_return ShareResult<PreparedShareRequest>::Failure(std::move(mem).Error());
        }
        staged.size_bytes = mem.Value()->size();
        staged.memory_bytes = std::move(mem).Value();
      }
    } else if (const auto* img_src = std::get_if<ImageSource>(&item.data->source)) {
      const auto span = img_src->image.EncodedBytes();
      if (span.empty()) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "ImageAsset attachment has no encoded image data");
      }
      if (span.size() > remaining) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Combined share attachments exceed the 256 MiB limit");
      }
      if (use_file_staging) {
        const File dest = session_dir->Child(unique_name);
        if (!co_await img_src->image.SaveAsync(dest)) {
          co_return Failure<PreparedShareRequest>(ShareErrorCode::ReadFailed,
                                                  "Could not write staged ImageAsset file");
        }
        staged.size_bytes = span.size();
        staged.staged_file = dest;
      } else {
        auto bytes = std::make_shared<Bytes>(span.begin(), span.end());
        staged.size_bytes = bytes->size();
        staged.memory_bytes = std::move(bytes);
      }
    } else if (const auto* bmp_src = std::get_if<BitmapSource>(&item.data->source)) {
      Bytes encoded;
      try {
        encoded = co_await bmp_src->bitmap.EncodeAsync(bmp_src->encode_options);
      } catch (const std::exception& ex) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::EncodeFailed,
                                                std::string("Could not encode share Bitmap: ") + ex.what());
      }
      if (encoded.empty()) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::EncodeFailed,
                                                "Bitmap encoding produced an empty image");
      }
      if (encoded.size() > remaining) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Combined share attachments exceed the 256 MiB limit");
      }
      if (use_file_staging) {
        const File dest = session_dir->Child(unique_name);
        const std::uint64_t encoded_size = encoded.size();
        if (!co_await dest.WriteBytesAsync(std::move(encoded))) {
          co_return Failure<PreparedShareRequest>(ShareErrorCode::ReadFailed,
                                                  "Could not write staged Bitmap file");
        }
        staged.size_bytes = encoded_size;
        staged.staged_file = dest;
      } else {
        auto bytes = std::make_shared<Bytes>(std::move(encoded));
        staged.size_bytes = bytes->size();
        staged.memory_bytes = std::move(bytes);
      }
    } else if (const auto* bytes_src = std::get_if<BytesSource>(&item.data->source)) {
      const auto& buf = bytes_src->bytes;
      const std::uint64_t len = buf ? buf->size() : 0;
      if (len > remaining) {
        co_return Failure<PreparedShareRequest>(ShareErrorCode::InvalidContent,
                                                "Combined share attachments exceed the 256 MiB limit");
      }
      if (use_file_staging) {
        const File dest = session_dir->Child(unique_name);
        Bytes copy = buf ? *buf : Bytes{};
        if (!co_await dest.WriteBytesAsync(std::move(copy))) {
          co_return Failure<PreparedShareRequest>(ShareErrorCode::ReadFailed,
                                                  "Could not write staged byte attachment");
        }
        staged.size_bytes = len;
        staged.staged_file = dest;
      } else {
        staged.size_bytes = len;
        staged.memory_bytes = buf ? buf : std::make_shared<const Bytes>();
      }
    }

    total_bytes += staged.size_bytes;
    prepared.attachments.push_back(std::move(staged));
  }

  co_return ShareResult<PreparedShareRequest>::Success(std::move(prepared));
}

} // namespace

StagingSession::StagingSession(std::optional<File> session_directory)
    : directory_(std::move(session_directory)) {}

StagingSession::~StagingSession() {
  if (!retain_on_destroy_) {
    CleanupNow();
  }
}

void StagingSession::CleanupNow() noexcept {
  if (!directory_) return;
  try {
    (void)directory_->DeleteRecursively();
  } catch (...) {
  }
  directory_.reset();
}

ShareAttachment Access::MakeAttachment(std::shared_ptr<const AttachmentData> data) {
  if (!data) return ShareAttachment{};
  auto impl = std::make_shared<ShareAttachment::Impl>();
  impl->data = std::move(data);
  return ShareAttachment(std::move(impl));
}

const std::shared_ptr<const AttachmentData>& Access::GetAttachmentData(
    const ShareAttachment& attachment) noexcept {
  static const std::shared_ptr<const AttachmentData> kEmpty{};
  return attachment.impl_ ? attachment.impl_->data : kEmpty;
}

bool IsValidUtf8(std::string_view value) noexcept {
  std::size_t i = 0;
  const std::size_t n = value.size();
  while (i < n) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    if (c == 0) return false;
    if (c <= 0x7F) {
      ++i;
      continue;
    }
    if ((c & 0xE0) == 0xC0) {
      if (i + 1 >= n) return false;
      const unsigned char c1 = static_cast<unsigned char>(value[i + 1]);
      if ((c1 & 0xC0) != 0x80) return false;
      const std::uint32_t cp = ((c & 0x1F) << 6) | (c1 & 0x3F);
      if (cp < 0x80) return false;
      i += 2;
      continue;
    }
    if ((c & 0xF0) == 0xE0) {
      if (i + 2 >= n) return false;
      const unsigned char c1 = static_cast<unsigned char>(value[i + 1]);
      const unsigned char c2 = static_cast<unsigned char>(value[i + 2]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
      const std::uint32_t cp = ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
      if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
      i += 3;
      continue;
    }
    if ((c & 0xF8) == 0xF0) {
      if (i + 3 >= n) return false;
      const unsigned char c1 = static_cast<unsigned char>(value[i + 1]);
      const unsigned char c2 = static_cast<unsigned char>(value[i + 2]);
      const unsigned char c3 = static_cast<unsigned char>(value[i + 3]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      const std::uint32_t cp =
          ((c & 0x07) << 18) | ((c1 & 0x3F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
      if (cp < 0x10000 || cp > 0x10FFFF) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

bool IsValidFileName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 255) return false;
  if (name == "." || name == "..") return false;
  if (!IsValidUtf8(name)) return false;
  for (const unsigned char ch : name) {
    if (ch < 0x20 || ch == 0x7F || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
        ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
      return false;
    }
  }
  return true;
}

std::optional<std::string> NormalizeMimeType(std::string_view mime_type) {
  if (mime_type.empty() || mime_type.size() > 255) return std::nullopt;
  const std::size_t slash = mime_type.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 >= mime_type.size()) {
    return std::nullopt;
  }
  if (mime_type.find('/', slash + 1) != std::string_view::npos) {
    return std::nullopt;
  }
  const auto type = mime_type.substr(0, slash);
  const auto subtype = mime_type.substr(slash + 1);
  for (const unsigned char ch : type) {
    if (!IsMimeTokenChar(ch)) return std::nullopt;
  }
  for (const unsigned char ch : subtype) {
    if (!IsMimeTokenChar(ch)) return std::nullopt;
  }
  return ToLowerAscii(mime_type);
}

std::string InferMimeTypeFromFileName(std::string_view file_name) {
  const auto dot = file_name.rfind('.');
  if (dot == std::string_view::npos || dot == 0 || dot + 1 >= file_name.size()) {
    return "application/octet-stream";
  }
  const std::string ext = ToLowerAscii(file_name.substr(dot + 1));
  if (ext == "txt" || ext == "log") return "text/plain";
  if (ext == "md" || ext == "markdown") return "text/markdown";
  if (ext == "csv") return "text/csv";
  if (ext == "html" || ext == "htm") return "text/html";
  if (ext == "json") return "application/json";
  if (ext == "xml") return "application/xml";
  if (ext == "pdf") return "application/pdf";
  if (ext == "zip") return "application/zip";
  if (ext == "gz" || ext == "tgz") return "application/gzip";
  if (ext == "png") return "image/png";
  if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
  if (ext == "gif") return "image/gif";
  if (ext == "webp") return "image/webp";
  if (ext == "bmp") return "image/bmp";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "heic") return "image/heic";
  if (ext == "heif") return "image/heif";
  if (ext == "mp3") return "audio/mpeg";
  if (ext == "wav") return "audio/wav";
  if (ext == "ogg") return "audio/ogg";
  if (ext == "m4a") return "audio/mp4";
  if (ext == "flac") return "audio/flac";
  if (ext == "mp4" || ext == "m4v") return "video/mp4";
  if (ext == "mov") return "video/quicktime";
  if (ext == "webm") return "video/webm";
  if (ext == "mkv") return "video/x-matroska";
  if (ext == "doc") return "application/msword";
  if (ext == "docx") {
    return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
  }
  if (ext == "xls") return "application/vnd.ms-excel";
  if (ext == "xlsx") {
    return "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
  }
  if (ext == "ppt") return "application/vnd.ms-powerpoint";
  if (ext == "pptx") {
    return "application/vnd.openxmlformats-officedocument.presentationml.presentation";
  }
  return "application/octet-stream";
}

bool IsAllowedShareUri(const Uri& uri) noexcept {
  const std::string scheme = ToLowerAscii(uri.Scheme());
  if (scheme != "http" && scheme != "https") {
    return false;
  }
  const auto authority = uri.Authority();
  return authority.has_value() && !authority->empty();
}

std::string SanitizeFallbackFileName(std::string_view candidate, std::string_view fallback) {
  if (IsValidFileName(candidate)) {
    return std::string(candidate);
  }
  std::string cleaned;
  cleaned.reserve(std::min<std::size_t>(candidate.size(), 255));
  if (IsValidUtf8(candidate)) {
    for (const unsigned char ch : candidate) {
      if (ch < 0x20 || ch == 0x7F || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
          ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
        cleaned.push_back('_');
      } else {
        cleaned.push_back(static_cast<char>(ch));
      }
      if (cleaned.size() >= 255) break;
    }
  }
  if (IsValidFileName(cleaned)) {
    return cleaned;
  }
  return std::string(fallback);
}

std::string MakeUniqueFileName(std::string_view desired, std::vector<std::string>& used_lower) {
  const std::string base = SanitizeFallbackFileName(desired, "file.bin");
  auto is_used = [&](const std::string& candidate) {
    const std::string lower = ToLowerAscii(candidate);
    return std::find(used_lower.begin(), used_lower.end(), lower) != used_lower.end();
  };
  if (!is_used(base)) {
    used_lower.push_back(ToLowerAscii(base));
    return base;
  }

  const auto dot = base.rfind('.');
  std::string stem = base;
  std::string ext;
  if (dot != std::string::npos && dot > 0) {
    stem = base.substr(0, dot);
    ext = base.substr(dot);
  }

  for (std::size_t suffix = 2;; ++suffix) {
    const std::string tag = " (" + std::to_string(suffix) + ")";
    const std::size_t max_stem = (ext.size() + tag.size() < 255) ? (255 - ext.size() - tag.size()) : 1;
    std::string truncated = stem.substr(0, std::min(stem.size(), max_stem));
    while (!truncated.empty() && !IsValidUtf8(truncated)) {
      truncated.pop_back();
    }
    if (truncated.empty()) truncated = "file";
    const std::string candidate = truncated + tag + ext;
    if (!is_used(candidate)) {
      used_lower.push_back(ToLowerAscii(candidate));
      return candidate;
    }
  }
}

std::string CommonMimeType(const std::vector<StagedAttachment>& attachments) {
  if (attachments.empty()) return "text/plain";
  std::string common = attachments.front().mime_type;
  for (std::size_t i = 1; i < attachments.size(); ++i) {
    const std::string& current = attachments[i].mime_type;
    if (common == current) continue;
    const auto slash_a = common.find('/');
    const auto slash_b = current.find('/');
    if (slash_a != std::string::npos && slash_b != std::string::npos &&
        common.substr(0, slash_a) == current.substr(0, slash_b)) {
      common = common.substr(0, slash_a) + "/*";
    } else {
      return "*/*";
    }
  }
  return common;
}

ShareResult<ValidatedContent> ValidateShareContent(const ShareContent& content) {
  ValidatedContent out;

  if (content.title) {
    if (!IsValidUtf8(*content.title)) {
      return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                       "ShareContent::title must be valid UTF-8 without NUL characters");
    }
    if (!content.title->empty()) {
      out.title = *content.title;
    }
  }

  if (content.text) {
    if (!IsValidUtf8(*content.text)) {
      return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                       "ShareContent::text must be valid UTF-8 without NUL characters");
    }
    if (!content.text->empty()) {
      out.text = *content.text;
    }
  }

  if (content.url) {
    if (!IsAllowedShareUri(*content.url)) {
      return Failure<ValidatedContent>(
          ShareErrorCode::InvalidContent,
          "ShareContent::url must be an absolute HTTP or HTTPS URI with a non-empty authority");
    }
    out.url = *content.url;
  }

  if (content.attachments.size() > kMaxAttachmentCount) {
    return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                     "Too many share attachments (maximum is 64)");
  }

  std::uint64_t known_total_bytes = 0;
  out.attachments.reserve(content.attachments.size());

  for (const auto& attachment : content.attachments) {
    const auto& data = Access::GetAttachmentData(attachment);
    if (!data) {
      return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                       "ShareContent::attachments contains an empty ShareAttachment");
    }

    if (data.get()->metadata.file_name && !IsValidFileName(*data->metadata.file_name)) {
      return Failure<ValidatedContent>(
          ShareErrorCode::InvalidContent,
          "ShareAttachmentMetadata::file_name must be a valid single filename segment");
    }
    if (data->metadata.mime_type && !NormalizeMimeType(*data->metadata.mime_type)) {
      return Failure<ValidatedContent>(
          ShareErrorCode::InvalidContent,
          "ShareAttachmentMetadata::mime_type must be a valid parameter-free MIME type");
    }

    std::optional<std::uint64_t> known_size;
    std::string fallback_name = "file.bin";

    if (const auto* ref = std::get_if<FileReferenceSource>(&data->source)) {
      if (ref->file.Type() != FileType::File) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "FileReference share attachments must be ordinary files");
      }
      known_size = ref->file.Size();
    } else if (const auto* image = std::get_if<ImageSource>(&data->source)) {
      if (!image->image.HasValue() || image->image.EncodedBytes().empty()) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "ImageAsset share attachment has no image data");
      }
      known_size = image->image.EncodedBytes().size();
      fallback_name = DefaultFileNameForImageFormat(image->image.Format());
    } else if (const auto* bitmap = std::get_if<BitmapSource>(&data->source)) {
      if (!bitmap->bitmap.HasValue()) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "Bitmap share attachment has no pixels");
      }
      if (bitmap->encode_options.format != ImageFormat::Png &&
          bitmap->encode_options.format != ImageFormat::Jpeg) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "Unsupported Bitmap encode format for sharing");
      }
      if (bitmap->encode_options.jpeg_quality < 0 || bitmap->encode_options.jpeg_quality > 100) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "Bitmap JPEG quality must be in the range 0 to 100");
      }
      fallback_name = DefaultFileNameForImageFormat(bitmap->encode_options.format);
    } else if (const auto* bytes = std::get_if<BytesSource>(&data->source)) {
      if (!data->metadata.file_name || !IsValidFileName(*data->metadata.file_name)) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "Byte share attachments require a valid file_name");
      }
      known_size = bytes->bytes ? bytes->bytes->size() : 0;
    }

    if (known_size) {
      if (*known_size > kMaxTotalAttachmentBytes - known_total_bytes) {
        return Failure<ValidatedContent>(ShareErrorCode::InvalidContent,
                                         "Combined share attachments exceed the 256 MiB limit");
      }
      known_total_bytes += *known_size;
    }

    std::string resolved_name;
    if (data->metadata.file_name) {
      resolved_name = *data->metadata.file_name;
    } else if (const auto derived = DeriveFileNameWithoutIo(*data)) {
      resolved_name = SanitizeFallbackFileName(*derived, fallback_name);
    } else {
      resolved_name = fallback_name;
    }

    std::string resolved_mime =
        DeriveMimeTypeWithoutIo(*data, resolved_name).value_or("application/octet-stream");

    out.attachments.push_back(ValidatedAttachment{
        .data = data,
        .file_name = std::move(resolved_name),
        .mime_type = std::move(resolved_mime),
        .known_size = known_size,
    });
  }

  if (!out.text && !out.url && out.attachments.empty()) {
    return Failure<ValidatedContent>(
        ShareErrorCode::InvalidContent,
        "ShareContent must contain non-empty text, a URL, or at least one attachment");
  }

  return ShareResult<ValidatedContent>::Success(std::move(out));
}

ShareResult<ShareOptions> ValidateShareOptions(const ShareOptions& options) {
  if (options.anchor_rect) {
    const Rect& r = *options.anchor_rect;
    if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.width) ||
        !std::isfinite(r.height) || r.width <= 0.0F || r.height <= 0.0F) {
      return Failure<ShareOptions>(
          ShareErrorCode::InvalidContent,
          "ShareOptions::anchor_rect must have finite coordinates and positive width and height");
    }
  }
  if (options.chooser_title && !IsValidUtf8(*options.chooser_title)) {
    return Failure<ShareOptions>(ShareErrorCode::InvalidContent,
                                 "ShareOptions::chooser_title must be valid UTF-8 without NUL characters");
  }
  return ShareResult<ShareOptions>::Success(options);
}

bool CapabilitiesSupportContent(const ShareCapabilities& caps, const ValidatedContent& content) noexcept {
  if (!caps.can_share) return false;
  const bool has_text = content.text.has_value();
  const bool has_url = content.url.has_value();
  const bool has_files = !content.attachments.empty();
  if (has_text && !caps.supports_text) return false;
  if (has_url && !caps.supports_url) return false;
  if (has_files && !caps.supports_files) return false;
  if (content.attachments.size() > 1 && !caps.supports_multiple_files) return false;
  if (has_files && (has_text || has_url) && !caps.supports_mixed_content) return false;
  return true;
}

Task<ShareResult<bool>> Backend::CanShareAsync(const ValidatedContent& content) const {
  auto caps = co_await QueryCapabilitiesAsync();
  if (!caps.Succeeded()) {
    co_return ShareResult<bool>::Failure(std::move(caps).Error());
  }
  co_return ShareResult<bool>::Success(CapabilitiesSupportContent(caps.Value(), content));
}

} // namespace detail

ShareAttachment::ShareAttachment(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}

ShareAttachment ShareAttachment::FromFile(File file, ShareAttachmentMetadata metadata) {
  auto data = std::make_shared<detail::AttachmentData>(detail::AttachmentData{
      .source = detail::FileSource{std::move(file)},
      .metadata = std::move(metadata),
  });
  return detail::Access::MakeAttachment(std::move(data));
}

ShareAttachment ShareAttachment::FromFileReference(FileReference file, ShareAttachmentMetadata metadata) {
  auto data = std::make_shared<detail::AttachmentData>(detail::AttachmentData{
      .source = detail::FileReferenceSource{std::move(file)},
      .metadata = std::move(metadata),
  });
  return detail::Access::MakeAttachment(std::move(data));
}

ShareAttachment ShareAttachment::FromImage(ImageAsset image, ShareAttachmentMetadata metadata) {
  auto data = std::make_shared<detail::AttachmentData>(detail::AttachmentData{
      .source = detail::ImageSource{std::move(image)},
      .metadata = std::move(metadata),
  });
  return detail::Access::MakeAttachment(std::move(data));
}

ShareAttachment ShareAttachment::FromBitmap(Bitmap bitmap, ImageEncodeOptions encode_options,
                                            ShareAttachmentMetadata metadata) {
  auto data = std::make_shared<detail::AttachmentData>(detail::AttachmentData{
      .source = detail::BitmapSource{std::move(bitmap), encode_options},
      .metadata = std::move(metadata),
  });
  return detail::Access::MakeAttachment(std::move(data));
}

ShareAttachment ShareAttachment::FromBytes(Bytes bytes, std::string file_name, std::string mime_type) {
  ShareAttachmentMetadata metadata;
  metadata.file_name = std::move(file_name);
  if (!mime_type.empty()) {
    metadata.mime_type = std::move(mime_type);
  }
  auto data = std::make_shared<detail::AttachmentData>(detail::AttachmentData{
      .source = detail::BytesSource{std::make_shared<const Bytes>(std::move(bytes))},
      .metadata = std::move(metadata),
  });
  return detail::Access::MakeAttachment(std::move(data));
}

bool ShareAttachment::HasValue() const noexcept {
  return impl_ && impl_->data;
}

std::optional<std::string> ShareAttachment::SuggestedFileName() const {
  if (!HasValue()) return std::nullopt;
  return detail::DeriveFileNameWithoutIo(*impl_->data);
}

std::optional<std::string> ShareAttachment::SuggestedMimeType() const {
  if (!HasValue()) return std::nullopt;
  const auto name = detail::DeriveFileNameWithoutIo(*impl_->data);
  return detail::DeriveMimeTypeWithoutIo(
      *impl_->data, name ? std::optional<std::string_view>(*name) : std::nullopt);
}

struct ShareService::Impl {
  std::shared_ptr<detail::Backend> backend;
  bool presentation_active = false;

  struct Lease {
    std::shared_ptr<Impl> impl;
    bool active = false;

    explicit Lease(std::shared_ptr<Impl> service) : impl(std::move(service)) {
      if (impl && !impl->presentation_active) {
        impl->presentation_active = true;
        active = true;
      }
    }

    ~Lease() {
      if (active && impl) {
        impl->presentation_active = false;
      }
    }

    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
  };
};

ShareService::ShareService(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

Task<ShareResult<ShareCapabilities>> ShareService::QueryCapabilitiesAsync() const {
  auto impl = impl_;
  if (!impl || !impl->backend) {
    co_return detail::Failure<ShareCapabilities>(ShareErrorCode::Unavailable,
                                                 "SystemShare service is unavailable");
  }
  co_return co_await impl->backend->QueryCapabilitiesAsync();
}

Task<ShareResult<bool>> ShareService::CanShareAsync(ShareContent content) const {
  auto impl = impl_;
  if (!impl || !impl->backend) {
    co_return detail::Failure<bool>(ShareErrorCode::Unavailable, "SystemShare service is unavailable");
  }
  auto validated = detail::ValidateShareContent(content);
  if (!validated.Succeeded()) {
    co_return ShareResult<bool>::Failure(std::move(validated).Error());
  }
  co_return co_await impl->backend->CanShareAsync(validated.Value());
}

Task<ShareResult<ShareOutcome>> ShareService::ShareAsync(WindowHandle owner, ShareContent content,
                                                         ShareOptions options) const {
  auto impl = impl_;
  if (!impl || !impl->backend) {
    co_return detail::Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                            "SystemShare service is unavailable");
  }
  if (!owner.IsOpen()) {
    co_return detail::Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                            "The originating window is no longer open");
  }

  auto validated_options = detail::ValidateShareOptions(options);
  if (!validated_options.Succeeded()) {
    co_return ShareResult<ShareOutcome>::Failure(std::move(validated_options).Error());
  }

  auto validated_content = detail::ValidateShareContent(content);
  if (!validated_content.Succeeded()) {
    co_return ShareResult<ShareOutcome>::Failure(std::move(validated_content).Error());
  }

  Impl::Lease lease(impl);
  if (!lease.active) {
    co_return detail::Failure<ShareOutcome>(ShareErrorCode::Busy,
                                            "Another system share presentation is already active");
  }

  auto can_share = co_await impl->backend->CanShareAsync(validated_content.Value());
  if (!can_share.Succeeded()) {
    co_return ShareResult<ShareOutcome>::Failure(std::move(can_share).Error());
  }
  if (!can_share.Value()) {
    co_return detail::Failure<ShareOutcome>(
        ShareErrorCode::Unsupported,
        "The requested share content is not supported on this platform or environment");
  }

  auto prepared = co_await detail::PrepareShareRequest(
      std::move(validated_content).Value(), std::move(validated_options).Value(),
      impl->backend->UsesFileStaging());
  if (!prepared.Succeeded()) {
    co_return ShareResult<ShareOutcome>::Failure(std::move(prepared).Error());
  }

  if (!owner.IsOpen()) {
    co_return detail::Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                            "The originating window closed before share presentation");
  }

  co_return co_await impl->backend->ShareAsync(std::move(owner), std::move(prepared).Value());
}

namespace detail {
namespace {

BackendFactory g_test_backend_factory;

} // namespace

void SetBackendFactoryForTesting(BackendFactory factory) {
  g_test_backend_factory = std::move(factory);
}

} // namespace detail

void Install(ApplicationContext& context) {
  auto impl = std::make_shared<ShareService::Impl>();
  impl->backend = detail::g_test_backend_factory ? detail::g_test_backend_factory()
                                                 : detail::CreateBackend();
  if (impl->backend) {
    impl->backend->Register(context);
  }
  context.Provide(std::shared_ptr<ShareService>(new ShareService(std::move(impl))));
}

} // namespace huxerui::systemshare
