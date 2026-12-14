#pragma once

#include <huxerui/app.h>
#include <huxerui/file.h>
#include <huxerui/huxerui.h>
#include <huxerui/systemshare.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace huxerui::systemshare::testing {

inline View EmptyRoot() {
  return Text("SystemShareTest");
}

inline void Check(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class TestUiWindow final : public huxerui::UiWindow {
public:
  TestUiWindow(huxerui::Runtime& runtime, huxerui::ViewFactory content,
               const huxerui::WindowOptions& options) {
    InitializeWindow(runtime, std::move(content), options, std::nullopt,
                     huxerui::WindowLifecycleState::Active);
  }

  ~TestUiWindow() override { Retire(); }

  void RequestFrameAt(double) override {}

  huxerui::FontMetrics Metrics(const huxerui::Font&) override { return {}; }

  huxerui::TextRunMetrics MeasureRun(std::string_view, const huxerui::TextStyle&,
                                     const huxerui::TextShapingOptions&) override {
    return {};
  }

  huxerui::TextLayoutMetrics MeasureText(const huxerui::AttributedText&, const huxerui::TextStyle&,
                                         float, const huxerui::TextLayoutOptions&) override {
    return {};
  }

  void RequestWindowCommand(huxerui::WindowCommand command) override {
    if (command == huxerui::WindowCommand::Close) {
      CloseWindow();
    }
  }
};

class TestRuntime final : public huxerui::Runtime {
public:
  TestRuntime()
      : Runtime([this](std::function<void()> callback) {
          std::lock_guard lock(mutex_);
          pending_.push_back(std::move(callback));
        }),
        storage_root_(CreateUniqueTempRoot()),
        application_(EmptyRoot,
                     huxerui::AppOptions{
                         .quit_on_last_window_closed = false,
                         .application_hooks = {
                             huxerui::systemshare::Install,
                             [this](huxerui::ApplicationContext&) {
                               app_handle_.emplace(huxerui::UseApplication());
                               app_tasks_ = huxerui::UseApplicationTaskScope();
                               service_ = huxerui::UseService<huxerui::systemshare::ShareService>();
                             },
                         },
                     }) {
    InitializeApplication(application_, huxerui::LaunchActivation{},
                          huxerui::ApplicationLifecycleState::Active);
  }

  ~TestRuntime() override {
    Retire();
    std::error_code ec;
    std::filesystem::remove_all(storage_root_, ec);
  }

  const std::filesystem::path& StorageRoot() const noexcept { return storage_root_; }

  huxerui::File CacheDirectory() const {
    return huxerui::File((storage_root_ / "cache").string());
  }

  huxerui::File TempDirectory() const {
    return huxerui::File((storage_root_ / "tmp").string());
  }

  const std::shared_ptr<huxerui::systemshare::ShareService>& Service() const noexcept {
    return service_;
  }

  huxerui::TaskScope Tasks() const noexcept { return app_tasks_; }

  huxerui::WindowHandle OpenTestWindow() {
    Check(app_handle_.has_value(), "ApplicationHandle was not captured during initialization");
    return app_handle_->OpenWindow(EmptyRoot, {.title = "TestWindow"});
  }

  std::size_t Pending() const {
    std::lock_guard lock(mutex_);
    return pending_.size();
  }

  void PumpOnce() {
    std::function<void()> callback;
    {
      std::lock_guard lock(mutex_);
      if (pending_.empty()) return;
      callback = std::move(pending_.front());
      pending_.pop_front();
    }
    callback();
  }

  void Pump(std::size_t max_iterations = 500) {
    std::size_t iterations = 0;
    while (Pending() > 0) {
      Check(++iterations < max_iterations, "Application callback queue did not settle");
      PumpOnce();
    }
  }

  template <class T>
  T RunTask(huxerui::Task<T> task, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    std::optional<T> output;
    std::exception_ptr failure;
    bool finished = false;

    app_tasks_.Launch([task = std::move(task), &output, &failure, &finished]() mutable -> huxerui::Task<void> {
      try {
        output.emplace(co_await std::move(task));
      } catch (...) {
        failure = std::current_exception();
      }
      finished = true;
    });

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!finished) {
      Pump();
      if (finished) break;
      Check(std::chrono::steady_clock::now() < deadline, "Timed out waiting for HuxerUI Task");
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Pump();

    if (failure) {
      std::rethrow_exception(failure);
    }
    Check(output.has_value(), "Task finished without producing an output value");
    return std::move(*output);
  }

private:
  static std::filesystem::path CreateUniqueTempRoot() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    const auto id = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto root = std::filesystem::temp_directory_path() /
                      ("huxerui-systemshare-test-" + std::to_string(now_ns) + "-" + std::to_string(id));
    std::filesystem::create_directories(root / "data");
    std::filesystem::create_directories(root / "cache");
    std::filesystem::create_directories(root / "tmp");
    return root;
  }

  bool SupportsMultipleWindows() const noexcept override { return true; }

  std::unique_ptr<huxerui::UiWindow> CreateUiWindow(
      huxerui::ViewFactory content, const huxerui::WindowOptions& options) override {
    return std::make_unique<TestUiWindow>(*this, std::move(content), options);
  }

  std::optional<huxerui::AppDirectories> CreateAppDirectories() override {
    return huxerui::AppDirectories{
        .executable_directory = std::nullopt,
        .data_directory = huxerui::File((storage_root_ / "data").string()),
        .cache_directory = huxerui::File((storage_root_ / "cache").string()),
        .temporary_directory = huxerui::File((storage_root_ / "tmp").string()),
    };
  }

  void OnRuntimeStopped() override {}

  mutable std::mutex mutex_;
  std::deque<std::function<void()>> pending_;
  std::filesystem::path storage_root_;
  huxerui::Application application_;
  std::optional<huxerui::ApplicationHandle> app_handle_;
  huxerui::TaskScope app_tasks_;
  std::shared_ptr<huxerui::systemshare::ShareService> service_;
};

} // namespace huxerui::systemshare::testing
