#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <roapi.h>
#include <shobjidl_core.h>
#include <winstring.h>
#include <windows.applicationmodel.datatransfer.h>
#include <windows.foundation.collections.h>
#include <windows.foundation.h>
#include <windows.storage.h>
#include <windows.storage.streams.h>

#include "../../../src/system_share_internal.h"

#include <huxerui/windows/platform_registry.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace huxerui::systemshare::detail {
namespace {

namespace ABI_DT = ABI::Windows::ApplicationModel::DataTransfer;
namespace ABI_F = ABI::Windows::Foundation;
namespace ABI_FC = ABI::Windows::Foundation::Collections;
namespace ABI_S = ABI::Windows::Storage;
namespace ABI_SS = ABI::Windows::Storage::Streams;

template <class T>
class ComPtr {
public:
  ComPtr() = default;
  ComPtr(std::nullptr_t) noexcept {}
  ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
    if (ptr_) ptr_->AddRef();
  }
  ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
  ~ComPtr() { Reset(); }

  ComPtr& operator=(const ComPtr& other) noexcept {
    if (this != &other) {
      Reset();
      ptr_ = other.ptr_;
      if (ptr_) ptr_->AddRef();
    }
    return *this;
  }

  ComPtr& operator=(ComPtr&& other) noexcept {
    if (this != &other) {
      Reset();
      ptr_ = other.ptr_;
      other.ptr_ = nullptr;
    }
    return *this;
  }

  void Reset() noexcept {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

  T* Get() const noexcept { return ptr_; }
  T* operator->() const noexcept { return ptr_; }
  T** Put() noexcept {
    Reset();
    return &ptr_;
  }
  void** PutVoid() noexcept {
    Reset();
    return reinterpret_cast<void**>(&ptr_);
  }
  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  template <class U>
  HRESULT As(ComPtr<U>& out) const noexcept {
    if (!ptr_) return E_POINTER;
    return ptr_->QueryInterface(IID_PPV_ARGS(out.Put()));
  }

private:
  T* ptr_ = nullptr;
};

class HString {
public:
  HString() = default;
  ~HString() { Reset(); }
  HString(const HString&) = delete;
  HString& operator=(const HString&) = delete;

  HRESULT Set(std::wstring_view text) noexcept {
    Reset();
    return WindowsCreateString(text.data(), static_cast<UINT32>(text.size()), &value_);
  }

  HSTRING Get() const noexcept { return value_; }

  void Reset() noexcept {
    if (value_) {
      WindowsDeleteString(value_);
      value_ = nullptr;
    }
  }

private:
  HSTRING value_ = nullptr;
};

std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int required =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                          nullptr, 0);
  if (required <= 0) return {};
  std::wstring out(static_cast<std::size_t>(required), L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                      out.data(), required);
  return out;
}

std::wstring ToWindowsPath(const File& file) {
  std::wstring wide = Utf8ToWide(file.Path());
  for (wchar_t& ch : wide) {
    if (ch == L'/') ch = L'\\';
  }
  return wide;
}

std::string FormatHr(std::string_view context, HRESULT hr) {
  std::ostringstream oss;
  oss << context << " (HRESULT 0x" << std::hex << static_cast<unsigned long>(hr) << ")";
  return oss.str();
}

struct RoInitGuard {
  HRESULT hr = E_FAIL;
  bool initialized = false;

  RoInitGuard() {
    hr = RoInitialize(RO_INIT_SINGLETHREADED);
    if (SUCCEEDED(hr)) {
      initialized = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
      hr = S_OK;
    }
  }

  ~RoInitGuard() {
    if (initialized) {
      RoUninitialize();
    }
  }
};

// Minimal WinRT IIterator<IStorageItem*> implementation.
class StorageItemIterator final : public ABI_FC::IIterator<ABI_S::IStorageItem*> {
public:
  explicit StorageItemIterator(std::vector<ComPtr<ABI_S::IStorageItem>> items)
      : items_(std::move(items)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) ||
        riid == __uuidof(ABI_FC::IIterator<ABI_S::IStorageItem*>)) {
      *ppv = static_cast<ABI_FC::IIterator<ABI_S::IStorageItem*>*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ref_count_.fetch_add(1) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG count = ref_count_.fetch_sub(1) - 1;
    if (count == 0) delete this;
    return count;
  }

  HRESULT STDMETHODCALLTYPE GetIids(ULONG* iid_count, IID** iids) override {
    if (!iid_count || !iids) return E_POINTER;
    *iid_count = 0;
    *iids = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* class_name) override {
    if (!class_name) return E_POINTER;
    *class_name = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* trust) override {
    if (!trust) return E_POINTER;
    *trust = BaseTrust;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE get_Current(ABI_S::IStorageItem** current) override {
    if (!current) return E_POINTER;
    if (index_ >= items_.size()) {
      *current = nullptr;
      return E_BOUNDS;
    }
    *current = items_[index_].Get();
    if (*current) (*current)->AddRef();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean* has_current) override {
    if (!has_current) return E_POINTER;
    *has_current = index_ < items_.size() ? TRUE : FALSE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE MoveNext(boolean* has_current) override {
    if (!has_current) return E_POINTER;
    if (index_ < items_.size()) ++index_;
    *has_current = index_ < items_.size() ? TRUE : FALSE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetMany(unsigned capacity, ABI_S::IStorageItem** value,
                                    unsigned* actual) override {
    if (!actual || (capacity > 0 && !value)) return E_POINTER;
    unsigned copied = 0;
    while (copied < capacity && index_ < items_.size()) {
      value[copied] = items_[index_].Get();
      if (value[copied]) value[copied]->AddRef();
      ++copied;
      ++index_;
    }
    *actual = copied;
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_count_{1};
  std::vector<ComPtr<ABI_S::IStorageItem>> items_;
  std::size_t index_ = 0;
};

// Minimal WinRT IIterable<IStorageItem*> implementation.
class StorageItemIterable final : public ABI_FC::IIterable<ABI_S::IStorageItem*> {
public:
  explicit StorageItemIterable(std::vector<ComPtr<ABI_S::IStorageItem>> items)
      : items_(std::move(items)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) ||
        riid == __uuidof(ABI_FC::IIterable<ABI_S::IStorageItem*>)) {
      *ppv = static_cast<ABI_FC::IIterable<ABI_S::IStorageItem*>*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ref_count_.fetch_add(1) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG count = ref_count_.fetch_sub(1) - 1;
    if (count == 0) delete this;
    return count;
  }

  HRESULT STDMETHODCALLTYPE GetIids(ULONG* iid_count, IID** iids) override {
    if (!iid_count || !iids) return E_POINTER;
    *iid_count = 0;
    *iids = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* class_name) override {
    if (!class_name) return E_POINTER;
    *class_name = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* trust) override {
    if (!trust) return E_POINTER;
    *trust = BaseTrust;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE First(ABI_FC::IIterator<ABI_S::IStorageItem*>** first) override {
    if (!first) return E_POINTER;
    *first = new StorageItemIterator(items_);
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_count_{1};
  std::vector<ComPtr<ABI_S::IStorageItem>> items_;
};

// WinRT IAsyncOperationCompletedHandler<StorageFile*> bridge.
using StorageFileCompletedBase = ABI_F::IAsyncOperationCompletedHandler<ABI_S::StorageFile*>;

class StorageFileCompletedHandler final : public StorageFileCompletedBase {
public:
  using Fn = std::function<void(ABI_F::IAsyncOperation<ABI_S::StorageFile*>*, AsyncStatus)>;
  explicit StorageFileCompletedHandler(Fn fn) : fn_(std::move(fn)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAgileObject) ||
        riid == __uuidof(StorageFileCompletedBase)) {
      *ppv = static_cast<StorageFileCompletedBase*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ref_count_.fetch_add(1) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG count = ref_count_.fetch_sub(1) - 1;
    if (count == 0) delete this;
    return count;
  }

  HRESULT STDMETHODCALLTYPE Invoke(ABI_F::IAsyncOperation<ABI_S::StorageFile*>* async_info,
                                   AsyncStatus status) override {
    if (fn_) fn_(async_info, status);
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_count_{1};
  Fn fn_;
};

// WinRT ITypedEventHandler<DataTransferManager*, DataRequestedEventArgs*> bridge.
using DataRequestedHandlerBase =
    ABI_F::ITypedEventHandler<ABI_DT::DataTransferManager*, ABI_DT::DataRequestedEventArgs*>;

class DataRequestedHandler final : public DataRequestedHandlerBase {
public:
  using Fn = std::function<void(ABI_DT::IDataTransferManager*, ABI_DT::IDataRequestedEventArgs*)>;
  explicit DataRequestedHandler(Fn fn) : fn_(std::move(fn)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(DataRequestedHandlerBase)) {
      *ppv = static_cast<DataRequestedHandlerBase*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ref_count_.fetch_add(1) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG count = ref_count_.fetch_sub(1) - 1;
    if (count == 0) delete this;
    return count;
  }

  HRESULT STDMETHODCALLTYPE Invoke(ABI_DT::IDataTransferManager* sender,
                                   ABI_DT::IDataRequestedEventArgs* args) override {
    if (fn_) fn_(sender, args);
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_count_{1};
  Fn fn_;
};

bool IsWindowsShareSupported() {
  RoInitGuard ro;
  if (FAILED(ro.hr)) return false;

  HString class_id;
  if (FAILED(class_id.Set(RuntimeClass_Windows_ApplicationModel_DataTransfer_DataTransferManager))) {
    return false;
  }

  ComPtr<ABI_DT::IDataTransferManagerStatics2> statics2;
  if (SUCCEEDED(RoGetActivationFactory(class_id.Get(), IID_PPV_ARGS(statics2.Put())))) {
    boolean supported = FALSE;
    if (SUCCEEDED(statics2->IsSupported(&supported))) {
      return supported != FALSE;
    }
  }

  ComPtr<IDataTransferManagerInterop> interop;
  return SUCCEEDED(RoGetActivationFactory(class_id.Get(), IID_PPV_ARGS(interop.Put())));
}

Task<ShareResult<ComPtr<ABI_S::IStorageFile>>> LoadStorageFileAsync(std::wstring path) {
  co_return co_await AwaitCallback<ShareResult<ComPtr<ABI_S::IStorageFile>>>(
      [path = std::move(path)](
          CallbackCompletion<ShareResult<ComPtr<ABI_S::IStorageFile>>> completion)
          -> std::function<void()> {
        HString storage_class;
        HRESULT hr = storage_class.Set(RuntimeClass_Windows_Storage_StorageFile);
        if (FAILED(hr)) {
          completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
              ShareErrorCode::PlatformFailure, FormatHr("Failed to allocate StorageFile class name", hr)));
          return {};
        }

        ComPtr<ABI_S::IStorageFileStatics> statics;
        hr = RoGetActivationFactory(storage_class.Get(), IID_PPV_ARGS(statics.Put()));
        if (FAILED(hr)) {
          completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
              ShareErrorCode::PlatformFailure, FormatHr("Failed to acquire StorageFile factory", hr)));
          return {};
        }

        HString path_str;
        hr = path_str.Set(path);
        if (FAILED(hr)) {
          completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
              ShareErrorCode::ReadFailed, FormatHr("Failed to allocate staged file path", hr)));
          return {};
        }

        ComPtr<ABI_F::IAsyncOperation<ABI_S::StorageFile*>> op;
        hr = statics->GetFileFromPathAsync(path_str.Get(), op.Put());
        if (FAILED(hr) || !op) {
          completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
              ShareErrorCode::ReadFailed, FormatHr("StorageFile::GetFileFromPathAsync failed", hr)));
          return {};
        }

        auto op_ref = op;
        ComPtr<StorageFileCompletedBase> handler;
        *handler.Put() = new StorageFileCompletedHandler(
            [completion, op_ref](ABI_F::IAsyncOperation<ABI_S::StorageFile*>* info,
                                 AsyncStatus status) {
              if (status != AsyncStatus::Completed || !info) {
                completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
                    ShareErrorCode::ReadFailed, "Loading staged Windows StorageFile did not complete"));
                return;
              }
              ComPtr<ABI_S::IStorageFile> file;
              const HRESULT res_hr = info->GetResults(file.Put());
              if (FAILED(res_hr) || !file) {
                completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
                    ShareErrorCode::ReadFailed, FormatHr("Failed to retrieve StorageFile result", res_hr)));
                return;
              }
              completion.Complete(ShareResult<ComPtr<ABI_S::IStorageFile>>::Success(std::move(file)));
            });

        hr = op->put_Completed(handler.Get());
        if (FAILED(hr)) {
          completion.Complete(Failure<ComPtr<ABI_S::IStorageFile>>(
              ShareErrorCode::ReadFailed, FormatHr("Failed to attach StorageFile completion handler", hr)));
          return {};
        }

        return [op_ref] {
          ComPtr<ABI_F::IAsyncInfo> async_info;
          if (SUCCEEDED(op_ref.As(async_info))) {
            (void)async_info->Cancel();
          }
        };
      });
}

std::string ResolveWindowsTitle(const PreparedShareRequest& request) {
  if (request.title && !request.title->empty()) {
    return *request.title;
  }
  if (!request.attachments.empty() && !request.attachments.front().file_name.empty()) {
    return request.attachments.front().file_name;
  }
  if (request.url && request.url->Authority() && !request.url->Authority()->empty()) {
    return std::string(*request.url->Authority());
  }
  return "Shared content";
}

class WindowsShareBackend final : public Backend {
public:
  Task<ShareResult<ShareCapabilities>> QueryCapabilitiesAsync() const override {
    ShareCapabilities caps;
    if (IsWindowsShareSupported()) {
      caps.can_share = true;
      caps.supports_text = true;
      caps.supports_url = true;
      caps.supports_files = true;
      caps.supports_multiple_files = true;
      caps.supports_mixed_content = true;
      caps.requires_user_activation = false;
      caps.reports_completion = false;
      caps.supports_anchor_rect = false;
    }
    co_return ShareResult<ShareCapabilities>::Success(caps);
  }

  Task<ShareResult<ShareOutcome>> ShareAsync(WindowHandle owner,
                                             PreparedShareRequest request) override {
    RoInitGuard ro;
    if (FAILED(ro.hr)) {
      co_return Failure<ShareOutcome>(ShareErrorCode::PlatformFailure,
                                      FormatHr("WinRT initialization failed", ro.hr));
    }

    HWND hwnd = nullptr;
    try {
      hwnd = huxerui::windows::GetPlatformWindow(owner);
    } catch (const std::exception& ex) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable, ex.what());
    }
    if (!hwnd || !IsWindow(hwnd)) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating Win32 window is unavailable");
    }

    // Pre-resolve staged files into WinRT StorageItems before triggering DataRequested
    // so DataRequested fills the DataPackage synchronously without nested deferrals.
    std::vector<ComPtr<ABI_S::IStorageItem>> storage_items;
    ComPtr<ABI_S::IStorageFile> first_image_file;
    storage_items.reserve(request.attachments.size());

    for (const auto& attachment : request.attachments) {
      if (!attachment.staged_file) {
        co_return Failure<ShareOutcome>(ShareErrorCode::ReadFailed,
                                        "Missing staged file path for Windows share");
      }
      auto loaded = co_await LoadStorageFileAsync(ToWindowsPath(*attachment.staged_file));
      if (!loaded.Succeeded()) {
        co_return ShareResult<ShareOutcome>::Failure(std::move(loaded).Error());
      }
      ComPtr<ABI_S::IStorageFile> file = std::move(loaded).Value();
      if (!first_image_file && attachment.mime_type.starts_with("image/")) {
        first_image_file = file;
      }
      ComPtr<ABI_S::IStorageItem> item;
      const HRESULT qi_hr = file.As(item);
      if (FAILED(qi_hr) || !item) {
        co_return Failure<ShareOutcome>(ShareErrorCode::PlatformFailure,
                                        FormatHr("Failed to convert StorageFile to IStorageItem", qi_hr));
      }
      storage_items.push_back(std::move(item));
    }

    if (!owner.IsOpen() || !IsWindow(hwnd)) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      "The originating Win32 window closed before share presentation");
    }

    HString dtm_class;
    HRESULT hr = dtm_class.Set(RuntimeClass_Windows_ApplicationModel_DataTransfer_DataTransferManager);
    if (FAILED(hr)) {
      co_return Failure<ShareOutcome>(ShareErrorCode::PlatformFailure,
                                      FormatHr("Failed to create DataTransferManager class name", hr));
    }

    ComPtr<IDataTransferManagerInterop> interop;
    hr = RoGetActivationFactory(dtm_class.Get(), IID_PPV_ARGS(interop.Put()));
    if (FAILED(hr) || !interop) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unsupported,
                                      FormatHr("Windows DataTransferManager interop is unavailable", hr));
    }

    ComPtr<ABI_DT::IDataTransferManager> manager;
    hr = interop->GetForWindow(hwnd, IID_PPV_ARGS(manager.Put()));
    if (FAILED(hr) || !manager) {
      co_return Failure<ShareOutcome>(ShareErrorCode::Unavailable,
                                      FormatHr("DataTransferManager::GetForWindow failed", hr));
    }

    struct ShareState {
      ComPtr<ABI_DT::IDataTransferManager> manager;
      EventRegistrationToken token{};
      bool registered = false;
      std::atomic<bool> settled{false};
      PreparedShareRequest request;
      std::vector<ComPtr<ABI_S::IStorageItem>> items;
      ComPtr<ABI_S::IStorageFile> first_image;
      std::shared_ptr<StagingSession> staging;

      void Unregister() noexcept {
        if (registered && manager) {
          (void)manager->remove_DataRequested(token);
          registered = false;
        }
      }
    };

    auto state = std::make_shared<ShareState>();
    state->manager = manager;
    state->staging = request.staging;
    state->request = std::move(request);
    state->items = std::move(storage_items);
    state->first_image = std::move(first_image_file);

    co_return co_await AwaitCallback<ShareResult<ShareOutcome>>(
        [state, interop, hwnd](CallbackCompletion<ShareResult<ShareOutcome>> completion)
            -> std::function<void()> {
          ComPtr<DataRequestedHandlerBase> handler;
          *handler.Put() = new DataRequestedHandler(
              [state, completion](ABI_DT::IDataTransferManager*,
                                  ABI_DT::IDataRequestedEventArgs* args) {
                if (state->settled.exchange(true)) return;
                state->Unregister();

                if (!args) {
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure, "Windows DataRequested provided null arguments"));
                  return;
                }

                ComPtr<ABI_DT::IDataRequest> data_req;
                HRESULT req_hr = args->get_Request(data_req.Put());
                if (FAILED(req_hr) || !data_req) {
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure, FormatHr("IDataRequestedEventArgs::get_Request failed", req_hr)));
                  return;
                }

                ComPtr<ABI_DT::IDataPackage> package;
                req_hr = data_req->get_Data(package.Put());
                if (FAILED(req_hr) || !package) {
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure, FormatHr("IDataRequest::get_Data failed", req_hr)));
                  return;
                }

                ComPtr<ABI_DT::IDataPackagePropertySet> props;
                req_hr = package->get_Properties(props.Put());
                if (FAILED(req_hr) || !props) {
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure, FormatHr("IDataPackage::get_Properties failed", req_hr)));
                  return;
                }

                HString title_hs;
                const std::string resolved_title = ResolveWindowsTitle(state->request);
                req_hr = title_hs.Set(Utf8ToWide(resolved_title));
                if (SUCCEEDED(req_hr)) {
                  req_hr = props->put_Title(title_hs.Get());
                }
                if (FAILED(req_hr)) {
                  completion.Complete(Failure<ShareOutcome>(
                      ShareErrorCode::PlatformFailure, FormatHr("Setting DataPackage title failed", req_hr)));
                  return;
                }

                if (state->request.text) {
                  HString text_hs;
                  req_hr = text_hs.Set(Utf8ToWide(*state->request.text));
                  if (SUCCEEDED(req_hr)) {
                    req_hr = package->SetText(text_hs.Get());
                  }
                  if (FAILED(req_hr)) {
                    completion.Complete(Failure<ShareOutcome>(
                        ShareErrorCode::PlatformFailure, FormatHr("Setting DataPackage text failed", req_hr)));
                    return;
                  }
                }

                if (state->request.url) {
                  HString uri_class;
                  ComPtr<ABI_F::IUriRuntimeClassFactory> uri_factory;
                  if (SUCCEEDED(uri_class.Set(RuntimeClass_Windows_Foundation_Uri)) &&
                      SUCCEEDED(RoGetActivationFactory(uri_class.Get(), IID_PPV_ARGS(uri_factory.Put())))) {
                    HString uri_hs;
                    ComPtr<ABI_F::IUriRuntimeClass> win_uri;
                    if (SUCCEEDED(uri_hs.Set(Utf8ToWide(state->request.url->ToString()))) &&
                        SUCCEEDED(uri_factory->CreateUri(uri_hs.Get(), win_uri.Put())) && win_uri) {
                      ComPtr<ABI_DT::IDataPackage2> package2;
                      if (SUCCEEDED(package.As(package2)) && package2) {
                        req_hr = package2->SetWebLink(win_uri.Get());
                      } else {
                        req_hr = package->SetUri(win_uri.Get());
                      }
                      if (FAILED(req_hr)) {
                        completion.Complete(Failure<ShareOutcome>(
                            ShareErrorCode::PlatformFailure, FormatHr("Setting DataPackage web link failed", req_hr)));
                        return;
                      }
                    }
                  }
                }

                if (!state->items.empty()) {
                  ComPtr<ABI_FC::IIterable<ABI_S::IStorageItem*>> iterable;
                  *iterable.Put() = new StorageItemIterable(state->items);
                  req_hr = package->SetStorageItemsReadOnly(iterable.Get());
                  if (FAILED(req_hr)) {
                    completion.Complete(Failure<ShareOutcome>(
                        ShareErrorCode::PlatformFailure,
                        FormatHr("Setting DataPackage storage items failed", req_hr)));
                    return;
                  }

                  if (state->first_image) {
                    HString stream_class;
                    ComPtr<ABI_SS::IRandomAccessStreamReferenceStatics> stream_statics;
                    if (SUCCEEDED(stream_class.Set(
                            RuntimeClass_Windows_Storage_Streams_RandomAccessStreamReference)) &&
                        SUCCEEDED(RoGetActivationFactory(stream_class.Get(),
                                                         IID_PPV_ARGS(stream_statics.Put())))) {
                      ComPtr<ABI_SS::IRandomAccessStreamReference> thumb;
                      if (SUCCEEDED(stream_statics->CreateFromFile(state->first_image.Get(), thumb.Put())) &&
                          thumb) {
                        (void)props->put_Thumbnail(thumb.Get());
                      }
                    }
                  }
                }

                // Receiving apps may read staged StorageFiles asynchronously after Share UI opens.
                if (state->staging) {
                  state->staging->RetainForExternalHandoff();
                }

                completion.Complete(ShareResult<ShareOutcome>::Success(
                    ShareOutcome{.status = ShareStatus::Dispatched, .target_id = std::nullopt}));
              });

          const HRESULT reg_hr = state->manager->add_DataRequested(handler.Get(), &state->token);
          if (FAILED(reg_hr)) {
            completion.Complete(Failure<ShareOutcome>(
                ShareErrorCode::PlatformFailure,
                FormatHr("DataTransferManager::add_DataRequested failed", reg_hr)));
            return {};
          }
          state->registered = true;

          const HRESULT show_hr = interop->ShowShareUIForWindow(hwnd);
          if (FAILED(show_hr)) {
            if (!state->settled.exchange(true)) {
              state->Unregister();
              completion.Complete(Failure<ShareOutcome>(
                  ShareErrorCode::PlatformFailure,
                  FormatHr("ShowShareUIForWindow failed", show_hr)));
            }
            return {};
          }

          return [state] {
            if (!state->settled.exchange(true)) {
              state->Unregister();
            }
          };
        });
  }
};

} // namespace

std::shared_ptr<Backend> CreateBackend() {
  return std::make_shared<WindowsShareBackend>();
}

} // namespace huxerui::systemshare::detail
