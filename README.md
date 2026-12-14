# Lib-SystemShare

Lib-SystemShare is a cross-platform C++20 native system share sheet library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) applications. It shares plain text, HTTP(S) links, local files, retained `FileReference` capabilities, encoded `ImageAsset` values, in-memory `Bitmap` images, and arbitrary byte buffers through each operating system's native share UI. Applications link `HuxerUI::SystemShare` and use the `huxerui::systemshare` namespace.

## Scope

Lib-SystemShare focuses strictly on outbound native system share sheets:

- Consumes HuxerUI Core `File`, `FileReference`, `Uri`, `ImageAsset`, `Bitmap`, and `Bytes` directly without requiring applications to manage temporary files or Android `FileProvider` XML.
- Does not launch external URLs or default file viewers (`OpenURI`, `ShellExecute`, `NSWorkspace`), handle inbound share targets, replace `FilePicker::SaveFileAsync()`, or silently fall back to `Clipboard`.
- Keeps printing in `Lib-Print`, photo-library browsing and direct gallery saving in `Lib-Media`, and custom peer-to-peer LAN transfers in `Lib-LocalNetwork`.

## Integration

The library targets HuxerUI 0.7.0. CMake consumers require CMake 3.20 or later and C++20. mcpp consumers use C++23.

### CMake

Load the HuxerUI SDK with `find_package(HuxerUI CONFIG REQUIRED)` and create your application target with `huxerui_add_app()`. Then add **one** of the following `huxerui_use_library()` declarations after your application target.

#### Git tag

Set `LIB_SYSTEMSHARE_TAG` to the plain name of an existing [Lib-SystemShare Git tag](https://github.com/HuxerUI/Lib-SystemShare/tags), such as `v0.1.0`, without a `refs/tags/` prefix.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::SystemShare
    URL "https://github.com/HuxerUI/Lib-SystemShare.git"
    TAG "${LIB_SYSTEMSHARE_TAG}"
)
```

#### Git commit

Set `LIB_SYSTEMSHARE_COMMIT` to the full 40-character Git SHA of the revision you want to pin.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::SystemShare
    URL "https://github.com/HuxerUI/Lib-SystemShare.git"
    COMMIT "${LIB_SYSTEMSHARE_COMMIT}"
)
```

Include `<huxerui/systemshare.h>` to access the [public API](include/huxerui/systemshare.h).

### mcpp

Add `SystemShare` as a Git dependency in your application's `mcpp.toml` and import the `SystemShare` C++ module:

```toml
[dependencies]
SystemShare = { git = "https://github.com/HuxerUI/Lib-SystemShare.git", tag = "v0.1.0" }
```

```cpp
import huxerui;
import SystemShare;
```

## Quick start

Register `huxerui::systemshare::Install` once in `AppOptions::application_hooks`. Acquire `ShareService` with `UseService<ShareService>()` and await operations inside a `TaskScope` on the application thread.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/systemshare.h>

using namespace huxerui;
using namespace huxerui::systemshare;

[[huxerui::composable]]
View ShareLinkPane() {
  const auto share = UseService<ShareService>();
  const auto window = UseWindow();
  const auto tasks = UseTaskScope();
  const auto status = UseState(std::string("Ready"));

  return Column {
      Button("Share HuxerUI").OnClick([share, window, tasks, status] {
        tasks.Launch([share, window, status]() -> Task<void> {
          auto result = co_await share->ShareAsync(
              window,
              ShareContent{
                  .title = "HuxerUI",
                  .text = "Cross-platform C++20 UI framework",
                  .url = Uri("https://github.com/HuxerUI/HuxerUI"),
              },
              ShareOptions{.chooser_title = "Share HuxerUI"});
          if (!result.Succeeded()) {
            status = result.Error().message;
          } else if (result->status == ShareStatus::Dismissed) {
            status = "Dismissed";
          } else {
            status = "Shared";
          }
        });
      }),
      Text(status),
  };
}

View App() {
  return MaterialTheme {ShareLinkPane()};
}

const Application application{
    App,
    {.application_hooks = {systemshare::Install}},
};
```

See [examples/preview/src/app.cpp](examples/preview/src/app.cpp) for a full interactive sample covering capability queries, text/URL sharing, `FilePicker` integration, rendered `Bitmap` sharing, and in-memory byte attachments.

## Sharing attachments

`ShareAttachment` is a copyable, shared-ownership descriptor supporting five input forms:

```cpp
// Existing ordinary local file
auto local_file = ShareAttachment::FromFile(File("/path/to/report.pdf"));

// Retained FileReference from FilePicker or MediaLibrary
auto picked_ref = ShareAttachment::FromFileReference(std::move(file_reference));

// Encoded PNG or JPEG ImageAsset (shared without re-encoding)
auto image_asset = ShareAttachment::FromImage(std::move(encoded_image));

// In-memory RGBA8 Bitmap (lazily encoded during ShareAsync)
auto bitmap_item = ShareAttachment::FromBitmap(
    std::move(bitmap),
    ImageEncodeOptions{.format = ImageFormat::Png},
    ShareAttachmentMetadata{.file_name = "snapshot.png"});

// Dynamically generated in-memory bytes
auto csv_item = ShareAttachment::FromBytes(std::move(csv_bytes), "export.csv", "text/csv");
```

Desktop and mobile backends stream local files and `FileReference` capabilities into an isolated temporary session under the application's cache directory before handoff. Duplicate filenames within the same request are disambiguated automatically while preserving extensions.

## Capabilities, outcomes, and limits

- **Capability discovery**: Call `ShareService::QueryCapabilitiesAsync()` before rendering share controls to adapt UI when `can_share` is `false` (for example, hiding the share button or offering explicit `Clipboard` / `FilePicker::SaveFileAsync()` actions).
- **Content pre-check**: Call `ShareService::CanShareAsync(content)` to test whether the current host accepts a specific payload shape. Malformed content returns `ShareErrorCode::InvalidContent`; valid but unsupported content returns `Success(false)`.
- **Dismissal vs. failure**: Dismissing the share sheet is not an error—it returns `ShareResult<ShareOutcome>::Success` with `ShareStatus::Dismissed`.
- **Completion observability**: iOS, macOS, and Web reliably distinguish `ShareStatus::Completed` and `ShareStatus::Dismissed`. Android and Windows hand off content to external processes without a universal delivery callback and report `ShareStatus::Dispatched`.
- **Task cancellation**: Canceling the owning `Task` suppresses result delivery and requests UI dismissal where supported without guaranteeing rollback of an external handoff.
- **Validation limits**: Requests accept at most `kMaxAttachmentCount` (64) attachments and `kMaxTotalAttachmentBytes` (256 MiB) combined. `ShareContent::url` requires an absolute `http` or `https` URI with a non-empty authority. Directories are rejected.
- **Web user activation**: Browsers require `navigator.share()` to be invoked during a transient user gesture. When sharing large attachments on Web, encode `Bitmap` values into `ImageAsset` or read `FileReference` bytes beforehand so `ShareAsync()` can invoke `navigator.share()` immediately inside the click handler.

## Platform support

| Platform | Native backend | Completion observability | Anchor rect | Notes |
| :--- | :--- | :--- | :---: | :--- |
| **iOS / iPadOS** | `UIActivityViewController` + `LPLinkMetadata` | `Completed` / `Dismissed` + `target_id` | iPadOS | Automatically anchors the iPadOS popover to `anchor_rect` or the safe-area center. |
| **Android** | `ACTION_SEND` / `ACTION_SEND_MULTIPLE` + `Intent.createChooser` | `Dispatched` (+ `target_id` on API 22+) | No | Bundles a zero-AndroidX read-only `ShareFileProvider` auto-registered via Manifest Merger as `${applicationId}.huxerui.systemshare.provider`. |
| **macOS** | `NSSharingServicePicker` | `Completed` / `Dismissed` + `target_id` | Yes | Converts logical top-left `anchor_rect` to AppKit view coordinates, falling back to cursor or window center. |
| **Windows** | WinRT `DataTransferManager` (`IDataTransferManagerInterop`) | `Dispatched` | No | Uses the WinRT COM ABI directly (no C++/WinRT headers required); reports `can_share = false` where unsupported. |
| **Linux** | Capability-gated (`can_share = false`) | N/A | No | Standard `xdg-desktop-portal` defines no cross-desktop share sheet; returns `Unsupported` without misrouting to `OpenURI` or `Email`. |
| **Web** | `navigator.share()` / `navigator.canShare()` | `Completed` / `Dismissed` | No | Requires a secure context and transient user activation (`ShareErrorCode::UserActivationRequired` on `NotAllowedError`). |

## Testing

Enable the test suite with `-DHUXERUI_SYSTEMSHARE_BUILD_TESTS=ON`:

```bash
cmake -S . -B build/tests -DHUXERUI_SYSTEMSHARE_BUILD_TESTS=ON
cmake --build build/tests --config Debug
ctest --test-dir build/tests -C Debug --output-on-failure
```

Platform-specific suites cover the shared contract (all 6 platform capability profiles, staging, concurrency, cancellation, and error semantics), Windows (`DataTransferManager` capability and window lifecycle), Android (C++ backend + JVM tests for `ShareFileProvider` path security, MIME resolution, and read-only enforcement), macOS (`NSSharingServicePicker` backend), iOS (`UIActivityViewController` backend), Linux (`Unsupported` capability contract), and Web (Emscripten WASM tests exercising `navigator.share` / `navigator.canShare` in Node).

## License

[MIT](LICENSE)
