#include "updater/update_platform.h"

#include <copyfile.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <unistd.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace crossdesk::updater {
namespace {
std::string ShellQuote(const std::string& value) {
  std::string result = "'";
  for (char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
  return result + "'";
}
std::string AppleScriptString(const std::string& value) {
  std::string result = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"') result += '\\';
    result += c;
  }
  return result + "\"";
}
bool VerifiedBundle(const fs::path& bundle, const std::string& version) {
  try {
    const auto contents = bundle / "Contents";
    if (!fs::is_directory(fs::symlink_status(bundle))) return false;
    if (!InstalledExecutable(contents / "MacOS" / "CrossDesk") ||
        !InstalledExecutable(contents / "MacOS" / "crossdesk_updater")) return false;
    std::string installed;
    if (Run("/usr/bin/plutil", {"-extract", "CFBundleVersion", "raw", "-o", "-",
                                (contents / "Info.plist").string()}, &installed) != 0 ||
        (installed != version + "\n" && installed != "v" + version + "\n")) return false;
    return Run("/usr/bin/codesign", {"--verify", "--deep", "--strict",
                "-R=identifier \"cn.crossdesk.app\"", bundle.string()}) == 0;
  } catch (const std::exception&) {
    return false;
  }
}

std::optional<int> TryRunViaLaunchDaemon(const fs::path& job) {
  const fs::path plist("/Library/LaunchDaemons/cn.crossdesk.updater.plist");
  const fs::path queue_dir("/Library/Application Support/CrossDesk/update-queue");
  std::error_code ec;
  if (!fs::is_regular_file(plist, ec) || !fs::is_directory(queue_dir, ec) ||
      access(queue_dir.c_str(), W_OK | X_OK) != 0) {
    return std::nullopt;
  }

  const fs::path exit_file = job / "daemon.exit";
  fs::remove(exit_file, ec);

  const fs::path tmp_req = queue_dir / ("job.request.tmp." + std::to_string(getpid()));
  const fs::path req = queue_dir / "job.request";
  {
    std::ofstream out(tmp_req, std::ios::binary | std::ios::trunc);
    if (!out) return std::nullopt;
    out << job.string() << '\n';
    out.flush();
    if (!out) return std::nullopt;
  }
  fs::rename(tmp_req, req, ec);
  if (ec) {
    fs::remove(tmp_req, ec);
    return std::nullopt;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
  while (std::chrono::steady_clock::now() < deadline) {
    if (fs::is_regular_file(exit_file, ec)) {
      std::ifstream in(exit_file);
      int rc = 1;
      if (in >> rc) return rc;
      return 1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  return std::nullopt;
}
}  // namespace
fs::path ExecutablePath() {
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::vector<char> buffer(size);
  if (_NSGetExecutablePath(buffer.data(), &size)) throw std::runtime_error("Cannot locate executable");
  return fs::canonical(buffer.data());
}
bool SupportedInstallation(const fs::path& application) {
  return application == fs::path("/Applications/CrossDesk.app/Contents/MacOS/CrossDesk") &&
         fs::is_regular_file(HelperPath(application));
}
int RunElevated(const fs::path& executable, const fs::path& job) {
  if (const auto daemon_rc = TryRunViaLaunchDaemon(job)) {
    return *daemon_rc;
  }
  // osascript maps all shell errors to exit 1. Return only the helper's exit
  // status as text, keeping installer output out of this protocol.
  const auto command = ShellQuote(executable.string()) + " --install " + ShellQuote(job.string()) +
                       " >/dev/null; echo $?";
  std::string status;
  if (Run("/usr/bin/osascript", {"-e", "do shell script " +
          AppleScriptString(command) + " with administrator privileges"}, &status) == 0) {
    for (auto outcome : {InstallResult::kInstalled, InstallResult::kNotStarted,
                         InstallResult::kVerifiedAfterFailure, InstallResult::kRepairRequired}) {
      const auto code = static_cast<int>(outcome);
      if (status == std::to_string(code) + "\n") return code;
    }
  }
  return 1;
}
void WaitForApplicationExit(const fs::path& application) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
  do {
    const int count = proc_listallpids(nullptr, 0);
    if (count <= 0) throw std::runtime_error("Cannot enumerate CrossDesk processes");
    std::vector<pid_t> pids(static_cast<std::size_t>(count) + 256);
    const int length = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (length <= 0 || length >= static_cast<int>(pids.size()))
      throw std::runtime_error("Cannot inspect all CrossDesk processes");
    bool running = false;
    for (int i = 0; i < length; ++i) {
      char path[PROC_PIDPATHINFO_MAXSIZE]{};
      if (proc_pidpath(pids[i], path, sizeof(path)) > 0) {
        if (fs::path(path) == application) running = true;
      } else {
        char name[1024]{};
        if (proc_name(pids[i], name, sizeof(name)) > 0 && std::string(name) == "CrossDesk")
          running = true;
      }
    }
    if (!running) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("CrossDesk is still running in another session");
}
InstallResult InstallPackage(const fs::path& package, const fs::path& application,
                             const Artifact& artifact) {
  const auto bundle = application.parent_path().parent_path().parent_path();
  auto previous = BuildVersion();
  if (!previous.empty() && previous.front() == 'v') previous.erase(0, 1);
  if (!VerifiedBundle(bundle, previous)) return InstallResult::kRepairRequired;

  // Keep a private, same-volume copy outside the disposable package stage.
  // copyfile clones individual files when possible and copies them otherwise.
  auto work = (bundle.parent_path() / ".crossdesk-update-XXXXXX").string();
  if (!mkdtemp(work.data())) return InstallResult::kNotStarted;
  const auto backup = fs::path(work) / bundle.filename();
  std::error_code ignored;
  if (copyfile(bundle.c_str(), backup.c_str(), nullptr,
               COPYFILE_ALL | COPYFILE_RECURSIVE | COPYFILE_CLONE | COPYFILE_NOFOLLOW) != 0 ||
      !VerifiedBundle(backup, previous)) {
    fs::remove_all(work, ignored);
    return InstallResult::kNotStarted;
  }

  const int code = Run("/usr/sbin/installer", {"-pkg", package.string(), "-target", "/"});
  if (code == 0 && VerifiedBundle(bundle, artifact.version)) {
    fs::remove_all(work, ignored);
    return InstallResult::kInstalled;
  }
  if (!VerifiedBundle(bundle, previous)) {
    // Never remove a live bundle to make room for the backup. If the installer
    // removed it, restore only into the still-vacant destination.
    const auto target = fs::symlink_status(bundle);
    const auto flags = fs::exists(target) ? RENAME_SWAP : RENAME_EXCL;
    if ((fs::exists(target) && !fs::is_directory(target)) ||
        !VerifiedBundle(backup, previous) ||
        renamex_np(backup.c_str(), bundle.c_str(), flags) != 0 ||
        !VerifiedBundle(bundle, previous)) return InstallResult::kRepairRequired;
  }
  fs::remove_all(work, ignored);
  return InstallResult::kVerifiedAfterFailure;
}
void NotifyRepairRequired(const std::string& message) {
  Launch("/usr/bin/osascript", {"-e", "display alert \"CrossDesk\" message " +
                                AppleScriptString(message) + " as critical"});
}
std::vector<std::string> RestartArguments() { return {}; }
void Restart(const fs::path&, const std::vector<std::string>&) {
  Launch("/usr/bin/open", {"/Applications/CrossDesk.app"});
}
}  // namespace crossdesk::updater
