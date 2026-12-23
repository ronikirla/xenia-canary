/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <chrono>
#include <ranges>

#include "xenia/emulator.h"

#include "config.h"
#include "third_party/fmt/include/fmt/format.h"
#include "third_party/tabulate/single_include/tabulate/tabulate.hpp"
#include "third_party/zarchive/include/zarchive/zarchivecommon.h"
#include "third_party/zarchive/include/zarchive/zarchivewriter.h"
#include "third_party/zarchive/src/sha_256.h"
#include "version.h"
#include "xenia/apu/audio_system.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/debugging.h"
#include "xenia/base/exception_handler.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/mapped_memory.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/base/system.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/backend/null_backend.h"
#include "xenia/cpu/cpu_flags.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/hid/input_driver.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/xtimer.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xthread.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"
#include "xenia/kernel/xbdm/xbdm_module.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_module.h"
#include "xenia/memory.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/imgui_crash_dialog.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/native_crash_dialog.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/devices/disc_image_device.h"
#include "xenia/vfs/devices/disc_zarchive_device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/null_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/virtual_file_system.h"

#if XE_ARCH_AMD64
#include "xenia/cpu/backend/x64/x64_backend.h"
#elif XE_ARCH_ARM64
#include "xenia/cpu/backend/a64/a64_backend.h"
#endif  // XE_ARCH

DEFINE_double(time_scalar, 1.0,
              "Scalar used to speed or slow time (1x, 2x, 1/2x, etc).",
              "General");

DEFINE_string(
    launch_module, "",
    "Executable to launch from the .iso or the package instead of default.xex "
    "or the module specified by the game. Leave blank to launch the default "
    "module.",
    "General");

DEFINE_bool(allow_game_relative_writes, false,
            "Not useful to non-developers. Allows code to write to paths "
            "relative to game://. Used for "
            "generating test data to compare with original hardware. ",
            "General");

DECLARE_bool(allow_plugins);

DEFINE_int32(priority_class, 0,
             "Forces Xenia to use different process priority than default one. "
             "It might affect performance and cause unexpected bugs. Possible "
             "values: 0 - Normal, 1 - Above normal, 2 - High",
             "General");

DECLARE_int32(console_type);

namespace xe {
using namespace xe::literals;

Emulator::GameConfigLoadCallback::GameConfigLoadCallback(Emulator& emulator)
    : emulator_(emulator) {
  emulator_.AddGameConfigLoadCallback(this);
}

Emulator::GameConfigLoadCallback::~GameConfigLoadCallback() {
  emulator_.RemoveGameConfigLoadCallback(this);
}

Emulator::Emulator(const std::filesystem::path& command_line,
                   const std::filesystem::path& storage_root,
                   const std::filesystem::path& content_root,
                   const std::filesystem::path& cache_root)
    : on_launch(),
      on_terminate(),
      on_exit(),
      command_line_(command_line),
      storage_root_(storage_root),
      content_root_(content_root),
      cache_root_(cache_root),
      title_name_(),
      title_version_(),
      display_window_(nullptr),
      memory_(),
      audio_system_(),
      audio_media_player_(),
      graphics_system_(),
      input_system_(),
      export_resolver_(),
      file_system_(),
      kernel_state_(),
      main_thread_(),
      title_id_(std::nullopt),
      game_info_database_(),
      paused_(false),
      restoring_(false),
      restore_fence_() {
  if (cvars::priority_class != 0) {
    if (SetProcessPriorityClass(cvars::priority_class)) {
      XELOGI("Higher priority class request: Successful. New priority: {}",
             cvars::priority_class);
    }
  }

#if XE_PLATFORM_WIN32 == 1
  // Show a disclaimer that links to the quickstart
  // guide the first time they ever open the emulator
  uint64_t persistent_flags = GetPersistentEmulatorFlags();
  if (!(persistent_flags & EmulatorFlagDisclaimerAcknowledged)) {
    if ((MessageBoxW(
             nullptr,
             L"DISCLAIMER: Xenia is not for enabling illegal activity, and "
             "support is unavailable for illegally obtained software.\n\n"
             "Please respect this policy as no further reminders will be "
             "given.\n\nThe quickstart guide explains how to use digital or "
             "physical games from your Xbox 360 console.\n\nWould you like "
             "to open it?",
             L"Xenia", MB_YESNO | MB_ICONQUESTION) == IDYES)) {
      LaunchWebBrowser(
          "https://github.com/xenia-canary/xenia-canary/wiki/"
          "Quickstart#how-to-rip-games");
    }
    SetPersistentEmulatorFlags(persistent_flags |
                               EmulatorFlagDisclaimerAcknowledged);
  }
#endif
}

Emulator::~Emulator() {
  // Note that we delete things in the reverse order they were initialized.

  if (display_window_) {
    xe::SetFatalErrorHandler(nullptr);
  }

  // Give the systems time to shutdown before we delete them.
  if (graphics_system_) {
    graphics_system_->Shutdown();
  }
  if (audio_system_) {
    audio_system_->Shutdown();
  }

  input_system_.reset();
  graphics_system_.reset();
  audio_system_.reset();
  audio_media_player_.reset();

  kernel_state_.reset();
  file_system_.reset();

  processor_.reset();

  export_resolver_.reset();

  ExceptionHandler::Uninstall(Emulator::ExceptionCallbackThunk, this);
}

X_STATUS Emulator::Setup(
    ui::Window* display_window, ui::ImGuiDrawer* imgui_drawer,
    bool require_cpu_backend, bool with_presentation,
    std::function<std::unique_ptr<apu::AudioSystem>(cpu::Processor*)>
        audio_system_factory,
    std::function<std::unique_ptr<gpu::GraphicsSystem>()>
        graphics_system_factory,
    std::function<std::vector<std::unique_ptr<hid::InputDriver>>(ui::Window*)>
        input_driver_factory) {
  X_STATUS result = X_STATUS_UNSUCCESSFUL;

  display_window_ = display_window;
  imgui_drawer_ = imgui_drawer;

  if (display_window_) {
    xe::SetFatalErrorHandler([this](std::string_view message) {
      xe::ui::CrashReport report;
      report.heading = "A fatal error occurred";
      report.description =
          "Emulation cannot continue and will close. Copy the details or "
          "attach the log when reporting this error.";
      report.details.emplace_back("Error", std::string(message));
      return ShowNativeCrashDialog(std::move(report));
    });
  }

  // Initialize clock.
  // 360 uses a 50MHz clock.
  Clock::set_guest_tick_frequency(50000000);
  // We could reset this with save state data/constant value to help replays.
  Clock::set_guest_system_time_base(Clock::QueryHostSystemTime());
  // This can be adjusted dynamically, as well.
  Clock::set_guest_time_scalar(cvars::time_scalar);

  // Before we can set thread affinity we must enable the process to use all
  // logical processors.
  xe::threading::EnableAffinityConfiguration();

  XELOGI("{}: Initializing Memory...", __func__);
  // Create memory system first, as it is required for other systems.
  memory_ = std::make_unique<Memory>();
  if (!memory_->Initialize()) {
    XELOGE("{}: Cannot initalize memory!", __func__);
    return result;
  }

  XELOGI("{}: Initializing Exports...", __func__);
  // Shared export resolver used to attach and query for HLE exports.
  export_resolver_ = std::make_unique<xe::cpu::ExportResolver>();

  std::unique_ptr<xe::cpu::backend::Backend> backend;
#if XE_ARCH_AMD64
  if (cvars::cpu == "x64") {
    backend.reset(new xe::cpu::backend::x64::X64Backend());
  }
#elif XE_ARCH_ARM64
  if (cvars::cpu == "a64") {
    backend.reset(new xe::cpu::backend::a64::A64Backend());
  }
#endif  // XE_ARCH
  if (cvars::cpu == "any") {
    if (!backend) {
#if XE_ARCH_AMD64
      backend.reset(new xe::cpu::backend::x64::X64Backend());
#elif XE_ARCH_ARM64
      backend.reset(new xe::cpu::backend::a64::A64Backend());
#endif  // XE_ARCH
    }
  }
  if (!backend && !require_cpu_backend) {
    backend.reset(new xe::cpu::backend::NullBackend());
  }

  XELOGI("{}: Initializing Processor...", __func__);
  // Initialize the CPU.
  processor_ = std::make_unique<xe::cpu::Processor>(memory_.get(),
                                                    export_resolver_.get());
  if (!processor_->Setup(std::move(backend))) {
    XELOGE("{}: Cannot initalize processor!", __func__);
    return X_STATUS_UNSUCCESSFUL;
  }

  XELOGI("{}: Initializing Audio...", __func__);
  // Initialize the APU.
  if (audio_system_factory) {
    audio_system_ = audio_system_factory(processor_.get());
    if (!audio_system_) {
      XELOGE("{}: Cannot initalize audio_system!", __func__);
      return X_STATUS_NOT_IMPLEMENTED;
    }
  }

  XELOGI("{}: Initializing Graphics...", __func__);
  // Initialize the GPU.
  graphics_system_ = graphics_system_factory();
  if (!graphics_system_) {
    XELOGE("{}: Cannot initalize graphics_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }

  XELOGI("{}: Initializing HID...", __func__);
  // Initialize the HID.
  input_system_ = std::make_unique<xe::hid::InputSystem>(display_window_);
  if (!input_system_) {
    XELOGE("{}: Cannot initalize input_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }
  if (input_driver_factory) {
    auto input_drivers = input_driver_factory(display_window_);
    for (size_t i = 0; i < input_drivers.size(); ++i) {
      input_system_->AddDriver(std::move(input_drivers[i]));
    }
  }

  result = input_system_->Setup();
  if (result) {
    return result;
  }

  // Add inputSystem to UI. Headless users such as the trace dumpers don't
  // provide an ImGui drawer.
  if (imgui_drawer_) {
    imgui_drawer_->LoadInputSystem(input_system_.get());
  }

  XELOGI("{}: Initializing VFS...", __func__);
  // Bring up the virtual filesystem used by the kernel.
  file_system_ = std::make_unique<xe::vfs::VirtualFileSystem>();

  patcher_ = std::make_unique<xe::patcher::Patcher>(storage_root_);

  XELOGI("{}: Initializing Kernel...", __func__);
  // Shared kernel state.
  kernel_state_ = std::make_unique<xe::kernel::KernelState>(this);
#define LOAD_KERNEL_MODULE(t) \
  static_cast<void>(kernel_state_->LoadKernelModule<kernel::t>())
  // HLE kernel modules.
  LOAD_KERNEL_MODULE(xboxkrnl::XboxkrnlModule);
  LOAD_KERNEL_MODULE(xam::XamModule);

  // 415608C3 anti-cheat checks if XDBM is loaded.
  if (cvars::console_type >= 0) {
    LOAD_KERNEL_MODULE(xbdm::XbdmModule);
  }
#undef LOAD_KERNEL_MODULE
  plugin_loader_ = std::make_unique<xe::patcher::PluginLoader>(
      kernel_state_.get(), storage_root() / "plugins");

  XELOGI("{}: Starting graphics_system...", __func__);
  // Setup the core components.
  result = graphics_system_->Setup(
      processor_.get(), kernel_state_.get(),
      display_window_ ? &display_window_->app_context() : nullptr,
      with_presentation);
  if (result) {
    XELOGE("{}: Failed to setup graphics_system!", __func__);
    return result;
  }

  if (audio_system_) {
    XELOGI("{}: Starting audio_system...", __func__);
    result = audio_system_->Setup(kernel_state_.get());
    if (result) {
      XELOGE("{}: Failed to setup audio_system!", __func__);
      return result;
    }
    audio_media_player_ = std::make_unique<apu::AudioMediaPlayer>(
        audio_system_.get(), kernel_state_.get());
    audio_media_player_->Setup();
  }

  // Initialize emulator fallback exception handling last.
  ExceptionHandler::Install(Emulator::ExceptionCallbackThunk, this);

  return result;
}

X_STATUS Emulator::TerminateTitle() {
  if (!is_title_open()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  kernel_state_->TerminateTitle();

  if (audio_media_player_) {
    audio_media_player_->ResetForTitleTermination();
  }

  if (graphics_system_) {
    graphics_system_->ClearGuestOutput();
  }

  // Destroying the main thread frees its stack and TLS, so it must happen
  // before the title memory is released. If another thread is still holding a
  // reference to it while waiting for it to exit, drop those guest allocations
  // through the title memory release instead.
  {
    std::lock_guard<std::mutex> lock(main_thread_mutex_);
    if (main_thread_) {
      main_thread_->DetachGuestAllocations();
    }
    main_thread_.reset();
  }

  // Release everything the title allocated, keeping the memory of host threads
  // created while it was running.
  memory_->ReleaseTitleAllocations(
      kernel_state_->GetHostThreadGuestAddresses());

  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->UnregisterSymbolicLink(kDefaultGameSymbolicLink);

  if (!title_mount_path_.empty()) {
    file_system_->UnregisterDevice(title_mount_path_);
    title_mount_path_.clear();
  }

  plugin_loader_->UnloadTitlePlugins();
  patcher_->Reset();

  title_id_ = std::nullopt;
  title_name_ = "";
  title_version_ = "";

  if (display_window_) {
    display_window_->ResetIcon();
  }

  on_terminate();
  return X_STATUS_SUCCESS;
}

const std::unique_ptr<vfs::Device> Emulator::CreateVfsDevice(
    const std::filesystem::path& path, const std::string_view mount_path) {
  // Must check if the type has changed e.g. XamSwapDisc
  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      auto parent_path = path.parent_path();
      return std::make_unique<vfs::HostPathDevice>(
          mount_path, parent_path, !cvars::allow_game_relative_writes);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      return kernel_state_->content_manager()->MountPackageUnregistered(
          mount_path, kernel_state_->content_manager()->OpenPackage(path));
    } break;
    case FileSignatureType::XISO: {
      return std::make_unique<vfs::DiscImageDevice>(mount_path, path);
    } break;
    case FileSignatureType::ZAR: {
      return std::make_unique<vfs::DiscZarchiveDevice>(mount_path, path);
    } break;
    case FileSignatureType::XBE:
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return nullptr;
      break;
  }
}

uint64_t Emulator::GetPersistentEmulatorFlags() {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = 0;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    // let the Set function create the key and initialize it to 0
    SetPersistentEmulatorFlags(0ULL);
    return 0ULL;
  }

  lstat = RegQueryValueExA(xenia_hkey, "XEFLAGS", nullptr, nullptr,
                           reinterpret_cast<LPBYTE>(&value), &value_size);
  RegCloseKey(xenia_hkey);
  if (lstat) {
    return 0ULL;
  }
  return value;
#else
  return EmulatorFlagDisclaimerAcknowledged;
#endif
}
void Emulator::SetPersistentEmulatorFlags(uint64_t new_flags) {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = new_flags;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    lstat = RegCreateKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  }

  lstat = RegSetValueExA(xenia_hkey, "XEFLAGS", 0, REG_QWORD,
                         reinterpret_cast<const BYTE*>(&value), 8);
  RegFlushKey(xenia_hkey);
  RegCloseKey(xenia_hkey);
#endif
}

X_STATUS Emulator::MountPath(const std::filesystem::path& path,
                             const std::string_view mount_path) {
  auto device = CreateVfsDevice(path, mount_path);
  if (!device || !device->Initialize()) {
    XELOGE(
        "Unable to mount the selected file, it is an unsupported format or "
        "corrupted.");
    return X_STATUS_NO_SUCH_FILE;
  }

  const std::string mpath = std::string(device->mount_path());

  if (!file_system_->RegisterDevice(std::move(device))) {
    XELOGE("Unable to register the input file to {}.", mount_path);
    return X_STATUS_NO_SUCH_FILE;
  }

  title_mount_path_ = mpath;

  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->UnregisterSymbolicLink(kDefaultGameSymbolicLink);
  file_system_->UnregisterSymbolicLink("plugins:");

  // Create symlinks to the device.
  file_system_->RegisterSymbolicLink(kDefaultGameSymbolicLink, mpath);
  file_system_->RegisterSymbolicLink(kDefaultPartitionSymbolicLink, mpath);

  return X_STATUS_SUCCESS;
}

Emulator::FileSignatureType Emulator::GetFileSignature(
    const std::filesystem::path& path) {
  FILE* file = xe::filesystem::OpenFile(path, "rb");

  if (!file) {
    return FileSignatureType::Unknown;
  }

  const uint64_t file_size = std::filesystem::file_size(path);
  constexpr int64_t header_size = 4;

  if (file_size < header_size) {
    return FileSignatureType::Unknown;
  }

  char file_magic[header_size];
  fread(file_magic, sizeof(file_magic), 1, file);

  fourcc_t magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  fclose(file);

  switch (magic_value) {
    case xe::cpu::kXEX0Signature:
      return FileSignatureType::XEX0;
    case xe::cpu::kXEXQSignature:
      return FileSignatureType::XEXQ;
    case xe::cpu::kXEXHSignature:
      return FileSignatureType::XEXH;
    case xe::cpu::kXEX25Signature:
      return FileSignatureType::XEX25;
    case xe::cpu::kXEX1Signature:
      return FileSignatureType::XEX1;
    case xe::cpu::kXEX2Signature:
      return FileSignatureType::XEX2;
    case xe::vfs::kCONSignature:
      return FileSignatureType::CON;
    case xe::vfs::kLIVESignature:
      return FileSignatureType::LIVE;
    case xe::vfs::kPIRSSignature:
      return FileSignatureType::PIRS;
    case xe::vfs::kXSFSignature:
      return FileSignatureType::XISO;
    case xe::cpu::kXBESignature:
      return FileSignatureType::XBE;
    case xe::cpu::kElfSignature:
      return FileSignatureType::ELF;
    default:
      break;
  }

  magic_value = make_fourcc(file_magic[0], file_magic[1], 0, 0);

  if (xe::kernel::kEXESignature == magic_value) {
    return FileSignatureType::EXE;
  }

  file = xe::filesystem::OpenFile(path, "rb");
  xe::filesystem::Seek(file, -header_size, SEEK_END);
  fread(file_magic, 1, header_size, file);
  fclose(file);

  magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  if (xe::vfs::kZarMagic == magic_value) {
    return FileSignatureType::ZAR;
  }

  // Check if XISO
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscImageDevice>("", path);

  XELOGI("Checking for XISO");

  if (device->Initialize()) {
    return FileSignatureType::XISO;
  }

  XELOGE("{}: {} ({:08X})", __func__, path.extension(), magic_value);
  return FileSignatureType::Unknown;
}

X_STATUS Emulator::LaunchPath(const std::filesystem::path& path) {
  X_STATUS mount_result = X_STATUS_SUCCESS;

  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      mount_result = MountPath(path, "\\Device\\Harddisk0\\Partition1");
      return mount_result ? mount_result : LaunchXexFile(path);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      mount_result = MountPath(path, "\\Device\\Package_0");
      return mount_result ? mount_result : LaunchStfsContainer(path);
    } break;
    case FileSignatureType::XISO: {
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscImage(path);
    } break;
    case FileSignatureType::XBE: {
      XELOGE("OG Xbox games are not supported");
      return X_STATUS_NOT_SUPPORTED;
    } break;
    case FileSignatureType::ZAR: {
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscArchive(path);
    } break;
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return X_STATUS_NOT_SUPPORTED;
      break;
  }
}

X_STATUS Emulator::LaunchXexFile(const std::filesystem::path& path) {
  // We create a virtual filesystem pointing to its directory and symlink
  // that to the game filesystem.
  // e.g., /my/files/foo.xex will get a local fs at:
  // \\Device\\Harddisk0\\Partition1
  // and then get that symlinked to game:\, so
  // -> game:\foo.xex
  // Get just the filename (foo.xex).
  auto file_name = path.filename();

  // Launch the game.
  auto fs_path = fmt::format("{}\\", kDefaultGameSymbolicLink) +
                 xe::path_to_utf8(file_name);
  X_STATUS result = CompleteLaunch(path, fs_path);

  if (XFAILED(result)) {
    return result;
  }

  kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;

  if (!kernel::IsSystemTitle(kernel_state_->title_id())) {
    return result;
  }

  const std::string mount_path =
      utf8::find_base_guest_path(kernel_state_->GetExecutableModule()->path());

  // System related symlinks. This should point to dashboard location in the
  // future.
  file_system_->RegisterSymbolicLink("\\SystemRoot", mount_path);

  auto module = kernel_state_->LoadUserModule("xam.xex");

  if (!module) {
    module = kernel_state_->LoadUserModule("$flash_xam.xex");
  }

  if (module) {
    result = kernel_state_->FinishLoadingUserModule(module, false);
  }

  return result;
}

X_STATUS Emulator::LaunchDiscImage(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchDiscArchive(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchStfsContainer(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kDownload;
  return result;
}

X_STATUS Emulator::LaunchDefaultModule(const std::filesystem::path& path) {
  cvars::launch_module = "";
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (XSUCCEEDED(result)) {
    kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;
    auto title_id = kernel_state_->title_id();
    if (!kernel::IsSystemTitle(title_id)) {
      // Assumption that any loaded game is loaded as a disc.
      kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
    }
  }
  return result;
}

X_STATUS Emulator::DataMigration(const uint64_t xuid) {
  uint32_t failure_count = 0;
  const std::string xuid_string = fmt::format("{:016X}", xuid);
  const std::string common_xuid_string = fmt::format("{:016X}", 0);
  const std::filesystem::path path_to_profile_data =
      content_root_ / xuid_string / "FFFE07D1" / "00010000" / xuid_string;
  // Filter directories inside. First we need to find any content type
  // directories.
  // Savefiles must go to user specific directory
  // Everything else goes to common
  const auto titles_to_move = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(content_root_), "[A-Fa-f0-9]{8}");

  for (const auto& title : titles_to_move) {
    if (xe::path_to_utf8(title.name) == "FFFE07D1" ||
        xe::path_to_utf8(title.name) == "00000000") {
      // SKip any dashboard/profile related data that was previously installed
      continue;
    }

    const auto content_type_dirs = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(title.path / title.name),
        "[A-Fa-f0-9]{8}");

    for (const auto& content_type : content_type_dirs) {
      const std::string used_xuid =
          xe::path_to_utf8(content_type.name) == "00000001"
              ? xuid_string
              : common_xuid_string;

      const auto previous_path = content_root_ / title.name / content_type.name;
      const auto path = content_root_ / used_xuid / title.name;

      if (!std::filesystem::exists(path)) {
        std::filesystem::create_directories(path);
      }

      std::error_code ec;
      std::filesystem::rename(previous_path, path / content_type.name, ec);

      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, previous_path, path / content_type.name, ec.message(),
               ec.value());
      }
    }
    // Other directories:
    // Headers - Just copy everything to both common and xuid locations
    // profile - ?
    if (std::filesystem::exists(title.path / title.name / "Headers")) {
      const auto xuid_path =
          content_root_ / xuid_string / title.name / "Headers";

      std::filesystem::create_directories(xuid_path);

      std::error_code ec;
      // Copy to specific user
      std::filesystem::copy(title.path / title.name / "Headers", xuid_path,
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::skip_existing,
                            ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, title.path / title.name / "Headers", xuid_path,
               ec.message(), ec.value());
      }

      const auto header_types =
          xe::filesystem::ListDirectories(title.path / title.name / "Headers");

      if (!(header_types.size() == 1 &&
            header_types.at(0).name == "00000001")) {
        const auto common_path =
            content_root_ / common_xuid_string / title.name / "Headers";

        std::filesystem::create_directories(common_path);

        // Copy to common, skip cases where only savefile header is available
        std::filesystem::copy(title.path / title.name / "Headers", common_path,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_existing,
                              ec);
        if (ec) {
          failure_count++;
          XELOGW(
              "{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
              __func__, title.path / title.name / "Headers", common_path,
              ec.message(), ec.value());
        }
      }

      if (!ec) {
        // Remove previous directory
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "Headers", ec);
      }
    }

    if (std::filesystem::exists(title.path / title.name / "profile")) {
      // Find directory with previous username. There should be only one!
      const auto old_profile_data =
          xe::filesystem::ListDirectories(title.path / title.name / "profile");

      xe::filesystem::FileInfo entry_to_copy = xe::filesystem::FileInfo();
      if (old_profile_data.size() != 1) {
        for (const auto& entry : old_profile_data) {
          if (entry.name == "User") {
            entry_to_copy = entry;
          }
        }
      } else {
        entry_to_copy = old_profile_data.front();
      }

      const auto path_from =
          title.path / title.name / "profile" / entry_to_copy.name;
      std::error_code ec;
      // Move files from inside to outside for convenience
      std::filesystem::rename(path_from, path_to_profile_data / title.name, ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, path_from, path_to_profile_data / title.name,
               ec.message(), ec.value());
      } else {
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "profile", ec);
      }
    }

    const auto remaining_file_list =
        xe::filesystem::ListDirectories(title.path / title.name);

    if (remaining_file_list.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(title.path / title.name, ec);
    }
  }

  std::string migration_status_message =
      fmt::format("Migration finished with {} {}.", failure_count,
                  failure_count == 1 ? "error" : "errors");

  if (failure_count) {
    migration_status_message.append(
        " For more information check xenia.log file.");
  }
  new xe::ui::HostNotificationWindow(imgui_drawer_, "Migration Status",
                                     migration_status_message, 0);
  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::ProcessContentPackageHeader(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.name_ = "Invalid Content Package!";
  installation_info.content_type_ = XContentType::kInvalid;
  installation_info.data_installation_path_ = xe::path_to_utf8(path.filename());

  auto package = kernel_state_->content_manager()->OpenPackage(path);
  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Cannot open package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto header = package->GetContainerHeader();

  if (!header || !header->content_header.is_magic_valid()) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Invalid Package Type!";
    return X_STATUS_INVALID_PARAMETER;
  }

  // Always install savefiles to user signed to slot 0.
  const auto profile =
      kernel_state_->xam_state()->profile_manager()->GetProfile(
          static_cast<uint8_t>(0));

  uint64_t xuid = header->content_metadata.profile_id;
  if (header->content_metadata.content_type == XContentType::kSavedGame &&
      profile) {
    xuid = profile->xuid();
  }

  installation_info.filename_ = path.filename();
  installation_info.data_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/{:08X}/", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()));

  installation_info.header_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/Headers/{:08X}/{}.header", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()),
          path.filename());

  installation_info.name_ =
      xe::to_utf8(header->content_metadata.display_name(XLanguage::kEnglish));
  installation_info.name_.append(
      fmt::format(" (filename: {})", installation_info.filename_));

  installation_info.content_type_ =
      static_cast<XContentType>(header->content_metadata.content_type);
  installation_info.content_size_ = package->GetPackageSize();
  installation_info.installation_state_ = InstallState::pending;

  installation_info.icon_ = imgui_drawer_->LoadImGuiIcon(
      std::span<const uint8_t>(header->content_metadata.title_thumbnail,
                               header->content_metadata.title_thumbnail_size));

  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::InstallContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Device initialization failed!";
    installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  if (!std::filesystem::exists(content_root())) {
    const std::error_code ec = xe::filesystem::CreateFolder(content_root());
    if (ec) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ = ec.message();
      installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return X_STATUS_ACCESS_DENIED;
    }
  }

  const auto disk_space = std::filesystem::space(content_root());
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  if (std::filesystem::exists(installation_info.data_installation_path_)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code =
        xe::filesystem::CreateFolder(installation_info.data_installation_path_);
    if (error_code) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ =
          "Cannot Create Content Directory!";
      installation_info.installation_result_ = error_code.value();
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return error_code.value();
    }
  }

  installation_info.installation_state_ = InstallState::installing;

  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package,
      installation_info.data_installation_path_ / installation_info.filename_,
      installation_info.header_installation_path_,
      installation_info.currently_installed_size_);

  if (error_code != X_ERROR_SUCCESS) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Cannot install package file!";
    installation_info.installation_result_ = error_code;
  } else {
    installation_info.installation_state_ = InstallState::installed;
    installation_info.currently_installed_size_ =
        installation_info.content_size_;
  }

  kernel_state()->BroadcastNotification(kXNotificationLiveContentInstalled, 0);

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());

  if (installation_info.content_type_ == XContentType::kProfile) {
    kernel_state_->xam_state()->profile_manager()->ReloadProfiles();
  }

  return error_code;
}

X_STATUS Emulator::ExtractContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Cannot mount package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto disk_space =
      std::filesystem::space(installation_info.data_installation_path_);
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  installation_info.installation_state_ = InstallState::installing;

  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package,
      installation_info.data_installation_path_ / installation_info.filename_,
      installation_info.header_installation_path_,
      installation_info.currently_installed_size_, true);

  installation_info.installation_result_ = error_code;
  installation_info.installation_state_ = error_code == X_STATUS_SUCCESS
                                              ? InstallState::installed
                                              : InstallState::failed;

  if (installation_info.currently_installed_size_ < package->GetPackageSize() &&
      error_code == X_STATUS_SUCCESS) {
    installation_info.currently_installed_size_ = package->GetPackageSize();
  }

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());

  return error_code;
}

X_STATUS Emulator::ExtractZarchivePackage(
    const std::filesystem::path& path,
    const std::filesystem::path& extract_dir) {
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscZarchiveDevice>("", path);
  if (!device->Initialize()) {
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  if (std::filesystem::exists(extract_dir)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code;
    std::filesystem::create_directories(extract_dir, error_code);
    if (error_code) {
      return error_code.value();
    }
  }

  uint64_t progress = 0;
  return vfs::VirtualFileSystem::ExtractDeviceFiles(device.get(), extract_dir,
                                                    progress);
}

X_STATUS Emulator::CreateZarchivePackage(
    const std::filesystem::path& inputDirectory,
    const std::filesystem::path& outputFile) {
  std::vector<uint8_t> buffer;
  buffer.resize(64 * 1024);

  std::error_code ec;
  PackContext packContext;
  packContext.outputFilePath = outputFile;

  ZArchiveWriter zWriter(
      [](int32_t partIndex, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile =
            std::ofstream(packContext->outputFilePath, std::ios::binary);

        if (!packContext->currentOutputFile.is_open()) {
          XELOGI("Failed to create output file: {}\n",
                 packContext->outputFilePath);
          packContext->hasError = true;
        }
      },
      [](const void* data, size_t length, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile.write(
            reinterpret_cast<const char*>(data), length);
      },
      &packContext);

  if (packContext.hasError) {
    return X_STATUS_UNSUCCESSFUL;
  }

  for (auto const& dirEntry :
       std::filesystem::recursive_directory_iterator(inputDirectory)) {
    std::filesystem::path pathEntry =
        std::filesystem::relative(dirEntry.path(), inputDirectory, ec);

    if (ec) {
      XELOGI("Failed to get relative path {}\n", dirEntry.path());
      return X_STATUS_UNSUCCESSFUL;
    }

    // Zarchive entry names are UTF-8 with '/' separators. generic_string()
    // would convert through the ANSI code page on Windows and throw on
    // characters it can't represent.
    const std::u8string archive_path_u8 = pathEntry.generic_u8string();
    const std::string archive_path(archive_path_u8.cbegin(),
                                   archive_path_u8.cend());

    if (dirEntry.is_directory()) {
      if (!zWriter.MakeDir(archive_path.c_str(), false)) {
        XELOGI("Failed to create directory {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }
    } else if (dirEntry.is_regular_file()) {
      // Don't pack itself to prevent infinite packing.
      if (dirEntry == outputFile) {
        continue;
      }

      XELOGI("Adding file: {}\n", pathEntry);

      if (!zWriter.StartNewFile(archive_path.c_str())) {
        XELOGI("Failed to create archive file {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }

      std::filesystem::path file_to_pack_path = inputDirectory / pathEntry;
      FILE* file = xe::filesystem::OpenFile(file_to_pack_path, "rb");

      if (!file) {
        XELOGI("Failed to open input file {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }

      const uint64_t file_size = std::filesystem::file_size(file_to_pack_path);
      uint64_t total_bytes_read = 0;

      while (total_bytes_read < file_size) {
        uint64_t bytes_read = fread(buffer.data(), 1, buffer.size(), file);

        total_bytes_read += bytes_read;

        zWriter.AppendData(buffer.data(), bytes_read);
      }

      fclose(file);
    }

    if (packContext.hasError) {
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  zWriter.Finalize();

  return X_STATUS_SUCCESS;
}

void Emulator::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;
  // Freeze guest-visible time once the GPU command processor is parked (it may
  // need guest vblank work while parking), before waiting for the frame
  // limiter to park, so time during the pause wait is not exposed to guest
  // frame timing when resuming.
  bool clock_suspended = false;
  if (graphics_system_) {
    graphics_system_->Pause([&clock_suspended]() {
      Clock::SuspendGuestClock();
      clock_suspended = true;
    });
  }
  if (!clock_suspended) {
    Clock::SuspendGuestClock();
  }
  if (audio_system_) {
    audio_system_->Pause();
  }
  // Park the dispatch worker between callbacks while guest threads still run,
  // so it never has to be suspended in the middle of guest code.
  if (kernel_state_) {
    kernel_state_->PauseDispatchThread();
  }

  auto lock = global_critical_region::AcquireDirect();
  auto threads =
      kernel_state()->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  auto current_thread = kernel::XThread::IsInThread()
                            ? kernel::XThread::GetCurrentThread()
                            : nullptr;
  for (auto thread : threads) {
    // Don't pause ourself or host threads.
    if (thread == current_thread || !thread->can_debugger_suspend()) {
      continue;
    }

    if (thread->is_running() && thread->thread() &&
        !thread->paused_by_emulator()) {
      thread->thread()->Suspend(nullptr);
      thread->set_paused_by_emulator(true);
    }
  }

  XELOGD("! EMULATOR PAUSED !");
}

void Emulator::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;
  XELOGD("! EMULATOR RESUMED !");

  // Let guest time advance again from this point, discarding the paused
  // duration, before anything that reads guest clocks can run.
  Clock::ResumeGuestClock();

  if (graphics_system_) {
    graphics_system_->Resume();
  }
  if (audio_system_) {
    audio_system_->Resume();
  }

  auto threads =
      kernel_state()->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  for (auto thread : threads) {
    thread->ResumeAfterEmulatorPause();
  }
  if (kernel_state_) {
    kernel_state_->ResumeDispatchThread();
  }
}

bool Emulator::AdvanceFrame() {
  if (!paused_.load() || !is_title_open() || restoring_.load() ||
      !graphics_system_) {
    return false;
  }
  const uint64_t previous_swap_count = graphics_system_->guest_swap_count();
  processor_->SetFrameAdvanceActive(true);
  Resume();
  const bool advanced = graphics_system_->WaitForGuestSwapAfter(
      previous_swap_count, std::chrono::milliseconds(5000));
  Pause();
  processor_->SetFrameAdvanceActive(false);
  if (!advanced) {
    XELOGW("Frame advance timed out waiting for a guest frame swap");
  }
  return advanced;
}

namespace {

struct SaveStateHeader {
  uint32_t format_version = 0;
  std::string build_commit;
  bool has_title_id = false;
  uint32_t title_id = 0;
  std::string title_version;
  uint32_t gpu_backend = 0;
  uint32_t edram_tile_count = 0;
  uint32_t draw_resolution_scale_x = 1;
  uint32_t draw_resolution_scale_y = 1;
  uint8_t has_edram_snapshot = 0;
  bool has_clock_state = false;
  Clock::GuestClockState clock_state;
};

void WriteSaveStateHeader(ByteStream* stream, const SaveStateHeader& header) {
  stream->Write(kEmulatorSaveSignature);
  stream->Write<uint32_t>(header.format_version);
  stream->Write(header.build_commit);
  stream->Write<uint8_t>(header.has_title_id ? 1 : 0);
  stream->Write<uint32_t>(header.title_id);
  stream->Write(header.title_version);
  stream->Write<uint32_t>(header.gpu_backend);
  stream->Write<uint32_t>(header.edram_tile_count);
  stream->Write<uint32_t>(header.draw_resolution_scale_x);
  stream->Write<uint32_t>(header.draw_resolution_scale_y);
  stream->Write<uint8_t>(header.has_edram_snapshot);
  if (header.format_version >= 3) {
    stream->Write<uint64_t>(header.clock_state.tick_count);
    stream->Write<uint64_t>(header.clock_state.system_time);
  }
  if (header.format_version >= 4) {
    stream->Write<uint64_t>(header.clock_state.interrupt_time);
  }
}

bool ReadSaveStateHeader(ByteStream* stream, SaveStateHeader* header) {
  if (stream->Read<uint32_t>() != kEmulatorSaveSignature) {
    return false;
  }
  header->format_version = stream->Read<uint32_t>();
  header->build_commit = stream->Read<std::string>();
  header->has_title_id = stream->Read<uint8_t>() != 0;
  header->title_id = stream->Read<uint32_t>();
  header->title_version = stream->Read<std::string>();
  header->gpu_backend = stream->Read<uint32_t>();
  header->edram_tile_count = stream->Read<uint32_t>();
  header->draw_resolution_scale_x = stream->Read<uint32_t>();
  header->draw_resolution_scale_y = stream->Read<uint32_t>();
  header->has_edram_snapshot = stream->Read<uint8_t>();
  if (header->format_version >= 3) {
    header->clock_state.tick_count = stream->Read<uint64_t>();
    header->clock_state.system_time = stream->Read<uint64_t>();
    header->has_clock_state = true;
  }
  if (header->format_version >= 4) {
    header->clock_state.interrupt_time = stream->Read<uint64_t>();
  }
  return !stream->has_error();
}

}  // namespace

bool Emulator::IsSaveStateSupported(std::string* out_reason) const {
  if (!processor_ || !processor_->stack_walker()) {
    if (out_reason) {
      *out_reason =
          "Save states are not supported on this platform (no stack walker).";
    }
    return false;
  }
  if (!graphics_system_ || !graphics_system_->command_processor() ||
      !graphics_system_->command_processor()->SupportsSaveState()) {
    if (out_reason) {
      *out_reason =
          "Save states are not supported by the active GPU backend.";
    }
    return false;
  }
  if (!memory_ || !audio_system_ || !kernel_state_) {
    if (out_reason) {
      *out_reason = "Save states are not available.";
    }
    return false;
  }
  if (processor_->execution_state() != cpu::ExecutionState::kRunning) {
    if (out_reason) {
      *out_reason = "The emulator is paused by the debugger.";
    }
    return false;
  }
  return true;
}

bool Emulator::CanSaveState(std::string* out_reason) const {
  if (!IsSaveStateSupported(out_reason)) {
    return false;
  }
  if (!title_id_.has_value() || !kernel_state_->is_title_open()) {
    if (out_reason) {
      *out_reason = "No title is running.";
    }
    return false;
  }
  if (restoring_) {
    if (out_reason) {
      *out_reason = "A save state is already being restored.";
    }
    return false;
  }
  return true;
}

bool Emulator::CanRestoreState(std::string* out_reason) const {
  if (!IsSaveStateSupported(out_reason)) {
    return false;
  }
  if (!title_id_.has_value() || !kernel_state_->is_title_open()) {
    if (out_reason) {
      *out_reason =
          "Launch the matching title before loading a save state.";
    }
    return false;
  }
  if (restoring_) {
    if (out_reason) {
      *out_reason = "A save state is already being restored.";
    }
    return false;
  }
  return true;
}

bool Emulator::SaveToFile(const std::filesystem::path& path,
                          std::string* out_error) {
  auto fail = [out_error](std::string message) {
    if (out_error) {
      *out_error = message;
    }
    XELOGE("Save state failed: {}", message);
    return false;
  };

  std::string reason;
  if (!CanSaveState(&reason)) {
    return fail(std::move(reason));
  }

  auto command_processor = graphics_system_->command_processor();
  SaveStateHeader header;
  header.format_version = kEmulatorSaveFormatVersion;
  header.build_commit = XE_BUILD_COMMIT;
  header.has_title_id = title_id_.has_value();
  header.title_id = title_id_.value_or(0);
  header.title_version = title_version_;
  header.gpu_backend =
      static_cast<uint32_t>(command_processor->GetSaveStateBackend());
  header.edram_tile_count = command_processor->GetSaveStateEdramTileCount();
  header.draw_resolution_scale_x =
      command_processor->GetSaveStateDrawResolutionScaleX();
  header.draw_resolution_scale_y =
      command_processor->GetSaveStateDrawResolutionScaleY();
  header.has_edram_snapshot =
      command_processor->SupportsSaveStateEdramSnapshot() ? 1 : 0;
  if (!header.has_edram_snapshot) {
    XELOGW(
        "Save state: this GPU backend/configuration does not support EDRAM "
        "snapshots; the state will be saved without EDRAM contents and "
        "rendering may be incomplete after loading.");
  }

  auto stream = FileByteStream::CreateForWrite(path);
  if (!stream) {
    return fail(fmt::format("Could not open save state file for writing: {}",
                            xe::path_to_utf8(path.filename())));
  }

  const bool was_paused = paused_.load();
  Pause();
  kernel_state_->SuspendTimestampUpdates();

  auto threads =
      kernel_state_->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  std::vector<kernel::object_ref<kernel::XThread>> guest_threads;
  guest_threads.reserve(threads.size());
  for (auto& thread : threads) {
    if (!thread->is_guest_thread()) {
      continue;
    }
    // A thread with multiple handles is returned once per handle.
    if (std::ranges::any_of(guest_threads, [&thread](const auto& existing) {
          return existing.get() == thread.get();
        })) {
      continue;
    }
    guest_threads.push_back(thread);
  }
  std::string prepare_error;
  bool threads_prepared = true;
  for (auto& thread : guest_threads) {
    if (!thread->PrepareSaveState(&prepare_error)) {
      threads_prepared = false;
      break;
    }
  }
  if (!threads_prepared) {
    for (auto& thread : guest_threads) {
      if (thread->is_guest_thread()) {
        thread->ClearPreparedSaveState(was_paused);
      }
    }
    processor_->OnSaveStateFinished();
    kernel_state_->ResumeTimestampUpdates();
    if (!was_paused) {
      Resume();
    }
    stream->Cancel();
    return fail(prepare_error);
  }

  header.clock_state = Clock::CaptureGuestClockState();
  header.has_clock_state = true;
  WriteSaveStateHeader(stream.get(), header);

  bool ok = true;
  std::string failed_stage;
  // It's important we don't hold the global lock here! XThreads need to step
  // forward (possibly through guarded regions) without worry!
  if (!processor_->Save(stream.get())) {
    ok = false;
    failed_stage = "processor";
  } else if (!graphics_system_->Save(stream.get())) {
    ok = false;
    failed_stage = "graphics system";
  } else if (!audio_system_->Save(stream.get())) {
    ok = false;
    failed_stage = "audio system";
  } else if (!kernel_state_->Save(stream.get())) {
    ok = false;
    failed_stage = "kernel state";
  } else if (!memory_->Save(stream.get())) {
    ok = false;
    failed_stage = "memory";
  }
  if (ok && !stream->has_error()) {
    stream->Write(kEmulatorSaveTrailerSignature);
  }

  for (auto& thread : guest_threads) {
    if (thread->is_guest_thread()) {
      thread->ClearPreparedSaveState(was_paused);
    }
  }
  processor_->OnSaveStateFinished();
  kernel_state_->ResumeTimestampUpdates();
  if (!was_paused) {
    Resume();
  }

  if (!ok) {
    stream->Cancel();
    return fail(fmt::format("Failed to serialize {}.", failed_stage));
  }
  if (stream->has_error()) {
    std::string error = stream->error();
    stream->Cancel();
    return fail(fmt::format("Failed to write save state: {}", error));
  }
  if (!stream->Commit()) {
    return fail(fmt::format("Failed to finish writing save state: {}",
                            stream->error()));
  }
  return true;
}

bool Emulator::RestoreFromFile(const std::filesystem::path& path,
                               std::string* out_error) {
  auto set_error = [out_error](std::string message) {
    if (out_error) {
      *out_error = message;
    }
    XELOGE("Restore save state failed: {}", message);
    return false;
  };

  std::string reason;
  if (!CanRestoreState(&reason)) {
    return set_error(std::move(reason));
  }

  auto stream = FileByteStream::OpenForRead(path);
  if (!stream) {
    return set_error(fmt::format("Could not open save state file: {}",
                                 xe::path_to_utf8(path.filename())));
  }

  SaveStateHeader header;
  if (!ReadSaveStateHeader(stream.get(), &header)) {
    return set_error("Invalid or truncated save state file.");
  }
  if (header.format_version < 2 ||
      header.format_version > kEmulatorSaveFormatVersion) {
    return set_error(fmt::format(
        "Unsupported save state format version {} (expected {}).",
        header.format_version, kEmulatorSaveFormatVersion));
  }
  if (header.build_commit != XE_BUILD_COMMIT) {
    XELOGW(
        "Restore save state: state was created by a different emulator "
        "build ({}); attempting restore.",
        header.build_commit);
  }
  if (!header.has_title_id || !title_id_.has_value() ||
      header.title_id != title_id_.value()) {
    return set_error("Save state belongs to a different title.");
  }
  if (header.title_version != title_version_) {
    return set_error(fmt::format(
        "Save state title version {} does not match the running title "
        "version {}.",
        header.title_version, title_version_));
  }
  auto command_processor = graphics_system_->command_processor();
  if (header.gpu_backend !=
      static_cast<uint32_t>(command_processor->GetSaveStateBackend())) {
    return set_error("Save state was created with a different GPU backend.");
  }
  const uint32_t current_edram_tile_count =
      command_processor->GetSaveStateEdramTileCount();
  const uint32_t current_scale_x =
      command_processor->GetSaveStateDrawResolutionScaleX();
  const uint32_t current_scale_y =
      command_processor->GetSaveStateDrawResolutionScaleY();
  if (header.edram_tile_count != current_edram_tile_count ||
      header.draw_resolution_scale_x != current_scale_x ||
      header.draw_resolution_scale_y != current_scale_y) {
    return set_error(fmt::format(
        "Save state GPU configuration ({} EDRAM tiles, {}x{} resolution "
        "scale) does not match the current configuration ({} EDRAM tiles, "
        "{}x{} resolution scale).",
        header.edram_tile_count, header.draw_resolution_scale_x,
        header.draw_resolution_scale_y, current_edram_tile_count,
        current_scale_x, current_scale_y));
  }
  if (header.has_edram_snapshot !=
      (command_processor->SupportsSaveStateEdramSnapshot() ? 1 : 0)) {
    return set_error(
        "Save state does not have the expected EDRAM snapshot.");
  }
  if (!header.has_edram_snapshot) {
    XELOGW(
        "Restore save state: this state has no EDRAM snapshot; rendering may "
        "be incomplete until the guest redraws the missing contents.");
  }

  const bool was_paused = paused_.load();
  restoring_ = true;
  Pause();
  // The restored state's guest-side vibration may be inactive even if a motor
  // was running; clear it so loading does not leave rumble stuck on.
  if (input_system_) {
    input_system_->StopVibration();
  }
  kernel_state_->SuspendTimestampUpdates();
  // Hold references to the old guest threads until they are terminated, then
  // detach their guest allocations. A reference may outlive the restore (for
  // example WaitUntilExit waiting on the old main thread), and its destructor
  // must not free allocations owned by the restored title.
  std::vector<kernel::object_ref<kernel::XThread>> old_guest_threads;
  for (auto& thread :
       kernel_state_->object_table()->GetObjectsByType<kernel::XThread>()) {
    if (thread->is_guest_thread()) {
      old_guest_threads.push_back(thread);
    }
  }
  // Keep the title's mounted content available while reloading its files for
  // the restore, and preserve its user modules and generated guest code so
  // restored threads do not stall recompiling functions after loading.
  kernel_state_->TerminateTitle(false, true);
  for (auto& thread : old_guest_threads) {
    thread->DetachGuestAllocations();
  }
  old_guest_threads.clear();
  if (audio_media_player_) {
    audio_media_player_->ResetForTitleTermination();
  }
  // Release the old main thread before anything in restored memory is rebuilt,
  // otherwise its destructor could free memory owned by the restored state.
  {
    std::lock_guard<std::mutex> lock(main_thread_mutex_);
    if (main_thread_) {
      main_thread_->DetachGuestAllocations();
    }
    main_thread_.reset();
  }
  // Free the old title's allocations so reloading modules can reserve their
  // guest address ranges before the restored page tables are put in place.
  memory_->ReleaseTitleAllocations(
      kernel_state_->GetHostThreadGuestAddresses());

  auto fail_restore = [&](std::string message) {
    // Drop any partially restored title state so the emulator does not keep
    // half-restored threads or objects.
    kernel_state_->TerminateTitle();
    if (audio_media_player_) {
      audio_media_player_->ResetForTitleTermination();
    }
    {
      std::lock_guard<std::mutex> lock(main_thread_mutex_);
      if (main_thread_) {
        main_thread_->DetachGuestAllocations();
      }
      main_thread_.reset();
    }
    memory_->ReleaseTitleAllocations(
        kernel_state_->GetHostThreadGuestAddresses());
    kernel_state_->ResumeTimestampUpdates();
    if (!was_paused) {
      Resume();
    }
    restoring_ = false;
    restore_fence_.Signal();
    return set_error(std::move(message));
  };

  bool ok = true;
  std::string failed_stage;
  if (!processor_->Restore(stream.get())) {
    ok = false;
    failed_stage = "processor";
  } else if (!graphics_system_->Restore(stream.get())) {
    ok = false;
    failed_stage = "graphics system";
  } else if (!audio_system_->Restore(stream.get())) {
    ok = false;
    failed_stage = "audio system";
  } else if (!kernel_state_->Restore(stream.get())) {
    ok = false;
    failed_stage = "kernel state";
  } else if (!memory_->Restore(stream.get())) {
    ok = false;
    failed_stage = "memory";
  } else {
    uint32_t trailer = stream->Read<uint32_t>();
    if (stream->has_error() || trailer != kEmulatorSaveTrailerSignature ||
        stream->offset() != stream->file_size()) {
      ok = false;
      failed_stage = "save state trailer";
    }
  }
  if (!ok) {
    return fail_restore(fmt::format("Could not restore {}.", failed_stage));
  }

  // Update the main thread.
  auto threads =
      kernel_state_->object_table()->GetObjectsByType<kernel::XThread>();
  {
    kernel::object_ref<kernel::XThread> restored_main_thread;
    for (auto thread : threads) {
      if (thread->main_thread()) {
        restored_main_thread = thread;
        break;
      }
    }
    if (!restored_main_thread) {
      XELOGW("RestoreFromFile: no main thread found in restored state");
    }
    std::lock_guard<std::mutex> lock(main_thread_mutex_);
    main_thread_ = restored_main_thread;
  }

  // Fix up host pointers stored in restored guest memory while everything is
  // still parked, before host workers can execute restored guest callbacks.
  for (auto& thread : threads) {
    thread->FixupRestoredPCRAfterMemoryRestore();
  }
  // Rebase the guest clock so the restored title continues from the saved
  // time instead of seeing a jump from process startup / save load delay.
  uint32_t ts_bundle_ptr = kernel_state_->GetKeTimestampBundle();
  uint64_t bundle_system_time = 0;
  uint64_t bundle_interrupt_time = 0;
  uint32_t bundle_uptime_ms = 0;
  if (ts_bundle_ptr) {
    auto* bundle =
        kernel_state_->memory()
            ->TranslateVirtual<kernel::X_TIME_STAMP_BUNDLE*>(ts_bundle_ptr);
    bundle_system_time = xe::load_and_swap<uint64_t>(&bundle->system_time);
    bundle_interrupt_time =
        xe::load_and_swap<uint64_t>(&bundle->interrupt_time);
    bundle_uptime_ms = xe::load_and_swap<uint32_t>(&bundle->tick_count);
  }
  if (header.format_version >= 3 && header.has_clock_state) {
    Clock::GuestClockState clock_state = header.clock_state;
    if (header.format_version < 4) {
      // Older saves do not store the interrupt time reference in the header;
      // recover it from the restored KeTimeStampBundle memory.
      clock_state.interrupt_time = bundle_interrupt_time;
    }
    Clock::RestoreGuestClockState(clock_state);
  } else if (bundle_system_time) {
    // Older saves do not carry the absolute tick reference; reconstruct it
    // from the restored KeTimeStampBundle (millisecond resolution).
    Clock::GuestClockState clock_state;
    clock_state.system_time = bundle_system_time;
    clock_state.tick_count = uint64_t(bundle_uptime_ms) * 50000ull;
    clock_state.interrupt_time = bundle_interrupt_time;
    Clock::RestoreGuestClockState(clock_state);
  }
  // Timers can only be armed once the restored memory and objects are final.
  auto timers =
      kernel_state_->object_table()->GetObjectsByType<kernel::XTimer>();
  for (auto& timer : timers) {
    timer->ArmRestoredTimer();
  }
  kernel_state_->ResumeTimestampUpdates();

  if (!was_paused) {
    // Resume the rest of the emulator before starting restored guest threads.
    Resume();
  }

  // Start restored guest threads according to their restored guest suspend
  // counts. If the emulator was paused, leave the restored threads parked as
  // if Emulator::Pause had suspended them so loading does not resume the game.
  for (auto& thread : threads) {
    thread->ApplyRestoredSuspendState(was_paused);
  }

  restoring_ = false;
  restore_fence_.Signal();
  return true;
}

const std::filesystem::path Emulator::GetNewDiscPath(
    std::string window_message) {
  // GTK only allows widgets to be built on the UI thread, and XamSwapDisc
  // calls this from a guest thread.
  ui::Window* window = display_window();
  if (window && !window->app_context().IsInUIThread()) {
    std::filesystem::path path;
    if (!window->app_context().CallInUIThreadSynchronous(
            [this, &window_message, &path]() {
              path = ShowDiscPicker(window_message);
            })) {
      return std::filesystem::path();
    }
    return path;
  }
  return ShowDiscPicker(window_message);
}

const std::filesystem::path Emulator::ShowDiscPicker(
    std::string window_message) {
  std::filesystem::path path = "";

  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_multi_selection(false);
  file_picker->set_title(!window_message.empty() ? window_message
                                                 : "Select Content Package");
  file_picker->set_extensions({
      {"Supported Files", "*.iso;*.xex;*.xcp;*.*"},
      {"Disc Image (*.iso)", "*.iso"},
      {"Xbox Executable (*.xex)", "*.xex"},
      {"All Files (*.*)", "*.*"},
  });

  if (file_picker->Show()) {
    auto selected_files = file_picker->selected_files();
    if (!selected_files.empty()) {
      path = selected_files[0];
    }
  }
  return path;
}

static std::string DescribeException(const Exception& ex) {
  switch (ex.code()) {
    case Exception::Code::kAccessViolation: {
      const char* op_str = "unknown";

      switch (ex.access_violation_operation()) {
        case Exception::AccessViolationOperation::kRead:
          op_str = "read";
          break;
        case Exception::AccessViolationOperation::kWrite:
          op_str = "write";
          break;
        default:
          break;
      }

      return fmt::format("Access violation ({}) at 0x{:016X}", op_str,
                         ex.fault_address());
    }
    case Exception::Code::kIllegalInstruction:
      return "Illegal instruction";
    default:
      return "Unknown exception";
  }
}

static std::string FormatCrashDump(kernel::XThread* thread,
                                   const cpu::ppc::PPCContext* context,
                                   uint32_t guest_pc,
                                   std::string_view exception) {
  std::string dump;
  dump.append("==== CRASH DUMP ====\n");
  dump.append(fmt::format("Thread ID (Host: 0x{:08X} / Guest: 0x{:08X})\n",
                          thread->thread()->system_id(), thread->thread_id()));
  dump.append(fmt::format("Thread Handle: 0x{:08X}\n", thread->handle()));
  dump.append(fmt::format("PC: 0x{:08X}\n", guest_pc));
  dump.append(
      fmt::format("LR: 0x{:08X}\n", static_cast<uint32_t>(context->lr)));
  dump.append(exception);
  dump.push_back('\n');

  dump.append("Registers:\n");

  for (int i = 0; i < 32; i++) {
    dump.append(fmt::format(" r{:<3} = {:016X}\n", i, context->r[i]));
  }

  for (int i = 0; i < 32; i++) {
    dump.append(fmt::format(" f{:<3} = {:016X} = (double){} = (float){}\n", i,
                            *reinterpret_cast<const uint64_t*>(&context->f[i]),
                            context->f[i],
                            *reinterpret_cast<const float*>(&context->f[i])));
  }

  for (int i = 0; i < 128; i++) {
    dump.append(
        fmt::format(" v{:<3} = [0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}]\n", i,
                    context->v[i].u32[0], context->v[i].u32[1],
                    context->v[i].u32[2], context->v[i].u32[3]));
  }

  return dump;
}

void Emulator::AddCrashReportContext(ui::CrashReport& report) {
  std::vector<std::pair<std::string, std::string>> title_details;

  if (is_title_open()) {
    title_details.emplace_back(
        "Title",
        fmt::format("{} ({:08X})",
                    title_name_.empty() ? "Unknown" : title_name_, title_id()));

    if (!title_version_.empty()) {
      title_details.emplace_back("Version", title_version_);
    }

    const xex2_opt_execution_info* exec_info =
        kernel_state_->GetExecutionInfo();

    if (exec_info) {
      title_details.emplace_back(
          "Media ID",
          fmt::format("{:08X}", static_cast<uint32_t>(exec_info->media_id)));
    }

    const auto executable = kernel_state_->GetExecutableModule();

    if (executable && executable->hash()) {
      title_details.emplace_back(
          "Module hash", fmt::format("{:016X}", executable->hash().value()));
    }
  }

  report.details.insert(report.details.begin(), title_details.begin(),
                        title_details.end());
  report.details.emplace_back("Platform", xe::GetPlatformDescription());
  report.details.emplace_back(
      "Build", XE_BUILD_BRANCH "@" XE_BUILD_COMMIT_SHORT " on " XE_BUILD_DATE);
}

void Emulator::ShowCrashDialog(ui::CrashReport report) {
  if (!display_window_ || !imgui_drawer_) {
    return;
  }

  AddCrashReportContext(report);

  display_window_->app_context().CallInUIThreadSynchronous([this, &report]() {
    xe::ui::ShowCrashDialog(imgui_drawer_, std::move(report));
  });
}

bool Emulator::ShowNativeCrashDialog(ui::CrashReport report) {
  if (!display_window_) {
    return false;
  }

  AddCrashReportContext(report);

  // Shown on the calling thread, as the UI thread may be blocked waiting on
  // whatever crashed.
  xe::ui::ShowNativeCrashDialog(report, display_window_);
  return true;
}

bool Emulator::ExceptionCallbackThunk(Exception* ex, void* data) {
  return reinterpret_cast<Emulator*>(data)->ExceptionCallback(ex);
}

bool Emulator::ExceptionCallback(Exception* ex) {
  // Check to see if the exception occurred in guest code.
  auto code_cache = processor()->backend()->code_cache();
  auto code_base = code_cache->execute_base_address();
  auto code_end = code_base + code_cache->total_size();

  if (!processor()->is_debugger_attached() && debugging::IsDebuggerAttached()) {
    // If Xenia's debugger isn't attached but another one is, pass it to that
    // debugger.
    return false;
  } else if (processor()->is_debugger_attached()) {
    // Let the debugger handle this exception. It may decide to continue past
    // it (if it was a stepping breakpoint, etc).
    return processor()->OnUnhandledException(ex);
  }

  if (!(ex->pc() >= code_base && ex->pc() < code_end)) {
    // Didn't occur in guest code. Let it pass.
    return false;
  }

  // Within range. Dump information into the log before pausing, Pause() can
  // block (e.g. waiting on the GPU/audio systems) and the dump would be lost.
  auto current_thread = kernel::XThread::GetCurrentThread();
  assert_not_null(current_thread);

  auto guest_function = code_cache->LookupFunction(ex->pc());
  assert_not_null(guest_function);

  auto context = current_thread->thread_state()->context();

  const uint32_t guest_pc =
      guest_function->MapMachineCodeToGuestAddress(ex->pc());
  const std::string exception_str = DescribeException(*ex);
  std::string crash_dump =
      FormatCrashDump(current_thread, context, guest_pc, exception_str);

  XELOGE("{}", crash_dump);
  FlushLog();

  // Pause the emulator and eat the exception.
  Pause();

  std::string function_str =
      guest_function->name().empty()
          ? fmt::format("sub_{:08X}", guest_function->address())
          : guest_function->name();

  if (guest_function->module()) {
    function_str =
        fmt::format("{} ({})", function_str, guest_function->module()->name());
  }

  std::string thread_str = fmt::format(
      "0x{:08X} (host 0x{:08X}, handle 0x{:08X})", current_thread->thread_id(),
      current_thread->thread()->system_id(), current_thread->handle());

  if (!current_thread->name().empty()) {
    thread_str = fmt::format("{} {}", current_thread->name(), thread_str);
  }

  xe::ui::CrashReport report;
  report.heading = "The game has crashed";
  report.description =
      "Emulation has been paused. Copy the details or attach the log when "
      "reporting this crash.";

  report.details.emplace_back("Exception", exception_str);
  report.details.emplace_back(
      "Address", fmt::format("0x{:08X} in {}", guest_pc, function_str));
  report.details.emplace_back(
      "Return address",
      fmt::format("0x{:08X}", static_cast<uint32_t>(context->lr)));
  report.details.emplace_back("Thread", thread_str);

  report.dump = std::move(crash_dump);

  ShowCrashDialog(std::move(report));

  // Now suspend ourself (we should be a guest thread).
  current_thread->Suspend(nullptr);

  // We should not arrive here!
  assert_always();
  return false;
}

void Emulator::WaitUntilExit() {
  while (true) {
    if (title_exit_request_ != TitleExitRequest::kNone) {
      break;
    }
    if (restoring_.load()) {
      restore_fence_.Wait();
      continue;
    }

    kernel::object_ref<kernel::XThread> waited_thread;
    {
      std::lock_guard<std::mutex> lock(main_thread_mutex_);
      waited_thread = main_thread_;
    }
    if (!waited_thread) {
      // A restore may have replaced the main thread without it being visible
      // when the wait started; wait for it if restoring is in progress now.
      if (restoring_.load()) {
        restore_fence_.Wait();
        continue;
      }
      break;
    }
    if (!waited_thread->thread()) {
      break;
    }

    // The title may also request to exit (launch another executable or return
    // to the dashboard) from any of its threads, it is then terminated from
    // the host. Keeping a reference to the waited thread keeps its handle
    // valid even if a restore replaces main_thread_ while waiting.
    xe::threading::WaitHandle* wait_handles[] = {waited_thread->thread(),
                                                 title_exit_event_.get()};
    xe::threading::WaitAny(wait_handles, xe::countof(wait_handles), false);

    if (title_exit_request_ != TitleExitRequest::kNone) {
      break;
    }
    if (restoring_.load()) {
      restore_fence_.Wait();
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(main_thread_mutex_);
      if (main_thread_.get() != waited_thread.get()) {
        // A restore installed a different main thread.
        continue;
      }
    }
    // The same main thread has exited. We're finished.
    break;
  }

  on_exit();
}

void Emulator::AddGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  // Check if already added.
  if (std::ranges::find(std::as_const(game_config_load_callbacks_), callback) !=
      game_config_load_callbacks_.cend()) {
    return;
  }
  game_config_load_callbacks_.push_back(callback);
}

void Emulator::RemoveGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  auto it =
      std::ranges::find(std::as_const(game_config_load_callbacks_), callback);
  if (it == game_config_load_callbacks_.cend()) {
    return;
  }
  if (game_config_load_callback_loop_next_index_ != SIZE_MAX) {
    // Actualize the next callback index after the erasure from the vector.
    size_t existing_index =
        size_t(std::distance(game_config_load_callbacks_.cbegin(), it));
    if (game_config_load_callback_loop_next_index_ > existing_index) {
      --game_config_load_callback_loop_next_index_;
    }
  }
  game_config_load_callbacks_.erase(it);
}

std::string Emulator::FindLaunchModule() {
  std::string path(fmt::format("{}\\", kDefaultGameSymbolicLink));

  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  if (!xam->loader_data().launch_path.empty()) {
    std::string symbolic_link_path;
    if (kernel_state_->file_system()->FindSymbolicLink(kDefaultGameSymbolicLink,
                                                       symbolic_link_path)) {
      std::filesystem::path file_path = symbolic_link_path;
      // Remove previous symbolic links.
      // Some titles can provide root within specific directory.
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultPartitionSymbolicLink);
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultGameSymbolicLink);

      file_path /= std::filesystem::path(xam->loader_data().launch_path);
      const auto registered_path =
          xe::path_to_utf8(file_path.parent_path()) + kGuestPathSeparator;

      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultPartitionSymbolicLink, registered_path);
      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultGameSymbolicLink, registered_path);

      return xe::path_to_utf8(file_path);
    }
  }

  if (!cvars::launch_module.empty()) {
    return path + cvars::launch_module;
  }

  return path + "default.xex";
}

static std::string format_version(xex2_version version) {
  // fmt::format doesn't like bit fields we use + to bypass it
  return fmt::format("{}.{}.{}.{}", +version.major, +version.minor,
                     +version.build, +version.qfe);
}

X_STATUS Emulator::CompleteLaunch(const std::filesystem::path& path,
                                  const std::string_view module_path) {
  // Making changes to the UI (setting the icon) and executing game config
  // load callbacks which expect to be called from the UI thread.
  // If not on UI thread, dispatch to it synchronously.
  if (!display_window_->app_context().IsInUIThread()) {
    X_STATUS result = X_STATUS_UNSUCCESSFUL;
    display_window_->app_context().CallInUIThreadSynchronous(
        [this, &path, &module_path, &result]() {
          result = CompleteLaunch(path, module_path);
        });
    return result;
  }

  // Setup NullDevices for raw HDD partition accesses
  // Cache/STFC code baked into games tries reading/writing to these
  // By using a NullDevice that just returns success to all IO requests it
  // should allow games to believe cache/raw disk was accessed successfully

  // NOTE: this should probably be moved to xenia_main.cc, but right now we
  // need to register the \Device\Harddisk0\ NullDevice _after_ the
  // \Device\Harddisk0\Partition1 HostPathDevice, otherwise requests to
  // Partition1 will go to this. Registering during CompleteLaunch allows us
  // to make sure any HostPathDevices are ready beforehand. (see comment above
  // cache:\ device registration for more info about why)
  auto null_paths = {std::string("\\Partition0"), std::string("\\Cache0"),
                     std::string("\\Cache1")};
  auto null_device =
      std::make_unique<vfs::NullDevice>("\\Device\\Harddisk0", null_paths);
  // Registered by a previously launched title.
  file_system_->UnregisterDevice(null_device->mount_path());

  if (null_device->Initialize()) {
    file_system_->RegisterDevice(std::move(null_device));
  }

  // Reset state.
  title_id_ = std::nullopt;
  title_name_ = "";
  title_version_ = "";
  display_window_->SetIcon(nullptr, 0);

  // Allow xam to request module loads.
  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  // Anything allocated from now on belongs to titles and is released when
  // they are terminated.
  if (!memory_->has_system_allocations()) {
    memory_->CaptureSystemAllocations();
  }

  XELOGI("Loading module {}", module_path);
  auto module = kernel_state_->LoadUserModule(module_path);
  if (!module) {
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_FOUND;
  }

  if (!module->is_executable()) {
    kernel_state_->UnloadUserModule(module, false);
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_SUPPORTED;
  }

  X_RESULT result = kernel_state_->ApplyTitleUpdate(module);
  if (XFAILED(result)) {
    XELOGE("Failed to apply title update! Cannot run module {}", path);
    return result;
  }

  result = kernel_state_->FinishLoadingUserModule(module);
  if (XFAILED(result)) {
    XELOGE("Failed to initialize user module {}", path);
    return result;
  }
  // Grab the current title ID.
  xex2_opt_execution_info* info = nullptr;
  uint32_t workspace_address = 0;
  module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &info);

  kernel_state_->memory()
      ->LookupHeapByType(false, 0x1000)
      ->Alloc(module->workspace_size(), 0x1000,
              kMemoryAllocationReserve | kMemoryAllocationCommit,
              kMemoryProtectRead | kMemoryProtectWrite, false,
              &workspace_address);

  if (!info) {
    title_id_ = 0;
  } else {
    title_id_ = info->title_id;
    auto title_version = info->version();
    if (title_version.value != 0) {
      title_version_ = format_version(title_version);
    }
  }

  // Try and load the resource database (xex only).
  if (module->title_id()) {
    auto title_id = fmt::format("{:08X}", module->title_id());

    // Load the per-game configuration file and make sure updates are handled
    // by the callbacks.
    config::LoadGameConfig(title_id);
    assert_true(game_config_load_callback_loop_next_index_ == SIZE_MAX);
    game_config_load_callback_loop_next_index_ = 0;
    while (game_config_load_callback_loop_next_index_ <
           game_config_load_callbacks_.size()) {
      game_config_load_callbacks_[game_config_load_callback_loop_next_index_++]
          ->PostGameConfigLoad();
    }
    game_config_load_callback_loop_next_index_ = SIZE_MAX;

    const auto db = kernel_state_->module_xdbf(module);

    game_info_database_ =
        std::make_unique<kernel::util::GameInfoDatabase>(db.get());
    kernel_state_->xam_state()->LoadSpaInfo(db.get());

    kernel_state_->xam_state()->user_tracker()->AddTitleToPlayedList();

    if (game_info_database_->IsValid()) {
      title_name_ = game_info_database_->GetTitleName(static_cast<XLanguage>(
          kernel_state_->xconfig()->ReadSetting<uint32_t>(
              kernel::XCONFIG_USER_CATEGORY, kernel::XCONFIG_USER_LANGUAGE)));
      XELOGI("Title name: {}", title_name_);

      // Show achievments data
      tabulate::Table table;
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Title", "Description", "Type", "Gamerscore"});

      const std::vector<kernel::util::GameInfoDatabase::Achievement>
          achievement_list = game_info_database_->GetAchievements();
      for (const kernel::util::GameInfoDatabase::Achievement& entry :
           achievement_list) {
        const std::string type = GetAchievementTypeName(
            kernel::xam::GetAchievementType(entry.flags));

        table.add_row({fmt::format("{}", entry.id), entry.label,
                       entry.description, type,
                       fmt::format("{}", entry.gamerscore)});
      }
      XELOGI("\n-------------------- ACHIEVEMENTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::Property>
          properties_list = game_info_database_->GetProperties();

      // 4D5307DC SPA contains a lot of properties, limit properties to log.
      const auto properties_list_limit =
          properties_list | std::views::take(150);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Name", "Matchmaking", "Data Size"});

      for (const kernel::util::GameInfoDatabase::Property& entry :
           properties_list_limit) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.data_size)});
      }

      std::string properties_totals;

      if (properties_list.size() > properties_list_limit.size()) {
        properties_totals =
            fmt::format("\nProperties: {}/{}", properties_list_limit.size(),
                        properties_list.size());
      }

      XELOGI("\n-------------------- PROPERTIES --------------------{}\n{}",
             properties_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::Context> contexts_list =
          game_info_database_->GetContexts();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row(
          {"ID", "Name", "Matchmaking", "Default Value", "Max Value"});

      for (const kernel::util::GameInfoDatabase::Context& entry :
           contexts_list) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.default_value),
                       fmt::format("{}", entry.max_value)});
      }
      XELOGI("\n-------------------- CONTEXTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::StatsView> stats_views =
          game_info_database_->GetStatsViews();

      // 4D5307EA SPA contains a lot of stats, limit views to log.
      const auto stats_views_limit = stats_views | std::views::take(100);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "View Type", "Name", "Skilled", "Arbitrated",
                     "Hidden", "Team View", "Online Only"});

      for (const kernel::util::GameInfoDatabase::StatsView& entry :
           stats_views_limit) {
        const std::string name =
            string_util::remove_eol(string_util::trim(entry.view.name));

        const std::string view_type =
            kernel::xam::GetViewTypeName(entry.view.view_type);

        table.add_row({fmt::format("{:08X}", entry.view.id), view_type, name,
                       entry.view.skilled ? "True" : "False",
                       entry.view.arbitrated ? "True" : "False",
                       entry.view.hidden ? "True" : "False",
                       entry.view.team_view ? "True" : "False",
                       entry.view.online_only ? "True" : "False"});
      }

      std::string stats_view_totals;

      if (stats_views.size() > stats_views_limit.size()) {
        stats_view_totals = fmt::format(
            "\nViews: {}/{}", stats_views_limit.size(), stats_views.size());
      }
      XELOGI("\n-------------------- STATS VIEWS --------------------{}\n{}",
             stats_view_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::PresenceMode>
          presence_modes = game_info_database_->GetPresenceModes();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"Context Value", "Contexts Count", "Properties Count"});

      for (const kernel::util::GameInfoDatabase::PresenceMode& entry :
           presence_modes) {
        table.add_row(
            {fmt::format("{}", entry.context_value),
             fmt::format("{}", entry.property_bag.contexts.size()),
             fmt::format("{}", entry.property_bag.properties.size())});
      }
      XELOGI("\n-------------------- PRESENCE MODES --------------------\n{}",
             table.str());

      auto icon_block = game_info_database_->GetIcon();
      if (!icon_block.empty()) {
        display_window_->SetIcon(icon_block.data(), icon_block.size());
      }
    }
  }

  // Initialize shader storage asynchronously - pipeline compilation happens in
  // background while the game goes through its normal startup (loading screens,
  // intro videos, etc.). With async_shader_compilation enabled, draws are
  // skipped until pipelines are ready, so this is safe. By the time actual
  // gameplay starts, most cached pipelines should be compiled.
  if (graphics_system_) {
    on_shader_storage_initialization(true);
    graphics_system_->InitializeShaderStorage(
        cache_root_, title_id_.value(), false,
        [this]() { on_shader_storage_initialization(false); });
  }

  auto main_thread = kernel_state_->LaunchModule(module);
  if (!main_thread) {
    return X_STATUS_UNSUCCESSFUL;
  }
  {
    std::lock_guard<std::mutex> lock(main_thread_mutex_);
    main_thread_ = main_thread;
  }
  on_launch(title_id_.value(), title_name_);

  // Plugins must be loaded after calling LaunchModule() and
  // FinishLoadingUserModule() which will apply TUs and patching to the main
  // xex.
  if (cvars::allow_plugins) {
    if (plugin_loader_->IsAnyPluginForTitleAvailable(title_id_.value(),
                                                     module->hash().value())) {
      plugin_loader_->LoadTitlePlugins(title_id_.value(),
                                       module->hash().value());
    }
  }

  // Resume the main thread now.
  // If the debugger has requested a suspend this will just decrement the
  // suspend count without resuming it until the debugger wants.
  main_thread_->Resume();

  return X_STATUS_SUCCESS;
}

}  // namespace xe
