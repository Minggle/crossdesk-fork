/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#include "version_checker.h"

#include <nlohmann/json.hpp>

#include "linux_update_download.h"
#include "network/https_request.h"
#include "rd_log.h"
#ifndef __OHOS__
#include "updater/update_core.h"
#include "updater/update_platform.h"
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace crossdesk {

#if 0
namespace {

using namespace std::chrono_literals;

size_t AppendManifest(char* data, size_t size, size_t count, void* context) {
  auto& body = *static_cast<std::string*>(context);
  constexpr size_t kMaxManifestBytes = 1024 * 1024;
  if (size != 1 || count > kMaxManifestBytes - body.size()) return 0;
  try {
    body.append(data, count);
    return count;
  } catch (...) {
    return 0;
  }
}

bool CanRetryVersionRequest(CURLcode code, long status) {
  if (code == CURLE_HTTP_RETURNED_ERROR) {
    return status == 408 || status == 500 || status == 502 ||
           status == 503 || status == 504;
  }
  return code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_RESOLVE_PROXY ||
         code == CURLE_COULDNT_CONNECT || code == CURLE_OPERATION_TIMEDOUT ||
         code == CURLE_SSL_CONNECT_ERROR || code == CURLE_SEND_ERROR ||
         code == CURLE_RECV_ERROR || code == CURLE_GOT_NOTHING ||
         code == CURLE_PARTIAL_FILE || code == CURLE_HTTP2 ||
         code == CURLE_HTTP2_STREAM;
}

void LogRequestFailure(CURL* request, int attempt, CURLcode code, long status,
                       size_t received) {
  long connect_status = 0;
  curl_easy_getinfo(request, CURLINFO_HTTP_CONNECTCODE, &connect_status);
  // Elapsed times from the start of the request. A stalled TLS handshake
  // and a stalled body both return CURLE_OPERATION_TIMEDOUT.
  auto elapsed_ms = [request](CURLINFO milestone) {
    curl_off_t us = 0;
    curl_easy_getinfo(request, milestone, &us);
    return us / 1000;
  };
  LOG_WARN("Failed to fetch version.json: attempt={}, curl={} ({}), CONNECT={}, "
           "HTTP={}, bytes={}, tcp_ms={}, tls_ms={}, total_ms={}",
           attempt, static_cast<int>(code), curl_easy_strerror(code), connect_status,
           status, received, elapsed_ms(CURLINFO_CONNECT_TIME_T),
           elapsed_ms(CURLINFO_APPCONNECT_TIME_T), elapsed_ms(CURLINFO_TOTAL_TIME_T));
}

#if defined(__linux__) && !defined(__OHOS__)
bool PathExists(const std::string& path) {
  if (path.empty()) {
    return false;
  }

  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

std::string GetEnvPathIfExists(const char* key) {
  const char* value = std::getenv(key);
  if (!value) {
    return "";
  }

  const std::string path = value;
  return PathExists(path) ? path : "";
}

std::string FindFirstExistingPath(
    const std::vector<std::string>& candidates) {
  for (const auto& candidate : candidates) {
    if (PathExists(candidate)) {
      return candidate;
    }
  }
  return "";
}

bool ConfigureLinuxCaCerts(CURL* request) {
  const std::string ca_file = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_FILE");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/cert.pem",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    });
  }();

  const std::string ca_dir = [&]() {
    const std::string env_path = GetEnvPathIfExists("SSL_CERT_DIR");
    if (!env_path.empty()) {
      return env_path;
    }

    return FindFirstExistingPath({
        "/etc/ssl/certs",
        "/etc/pki/tls/certs",
        "/etc/openssl/certs",
    });
  }();

  return (ca_file.empty() ||
          curl_easy_setopt(request, CURLOPT_CAINFO, ca_file.c_str()) == CURLE_OK) &&
         (ca_dir.empty() ||
          curl_easy_setopt(request, CURLOPT_CAPATH, ca_dir.c_str()) == CURLE_OK);
}
#endif

UpdateCheckResult ParseManifest(const std::string& body) {
  try {
    const auto manifest = nlohmann::json::parse(body);
    auto info = ParseVersionInfo(manifest);
    if (info) {
#if defined(__OHOS__)
      // A Linux package cannot be installed by Harmony's package manager.
      // Until the manifest has a Harmony artifact, use the release website.
      info->download_url = "https://crossdesk.cn";
#elif defined(__linux__)
      std::string architecture;
#if defined(__x86_64__)
      architecture = "amd64";
#elif defined(__aarch64__)
      architecture = "arm64";
#endif
      std::error_code error;
      const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
      info->download_url = LinuxUpdateDownloadUrl(
          manifest, *info, architecture,
          error ? std::filesystem::path{} : executable.parent_path());
#endif
#ifndef __OHOS__
      const auto platform = updater::PlatformKey(updater::ExecutablePath(),
#if CROSSDESK_PORTABLE
                                                 true
#else
                                                 false
#endif
      );
#if !defined(__linux__)
      info->download_url = updater::DownloadUrl(manifest.dump(), platform, info->version);
#endif
#if !CROSSDESK_PORTABLE
      if (updater::DownloadUrl(manifest.dump(), platform, info->version) != "https://crossdesk.cn")
        info->update_envelope = updater::SignedDownload(manifest.dump(), platform);
#endif
#endif
      LOG_INFO("Fetched version.json: latest_version={}, releaseDate={}, patch={}",
               info->version, info->release_date, info->patch);
      return std::move(*info);
    }
    LOG_WARN("version.json does not contain a valid version");
  } catch (const std::exception& e) {
    LOG_WARN("Failed to parse version.json: {}", e.what());
  }
  return UpdateCheckError::Failed;
}

}  // namespace
#endif

UpdateCheckResult CheckUpdateViaProxy(const HttpProxyRoute& proxy) {
  (void)proxy;
  LOG_INFO("Official update check is disabled in this custom self-hosted build");
  return UpdateCheckError::Failed;
}

UpdateCheckResult CheckUpdate() {
  LOG_INFO("Official update check is disabled in this custom self-hosted build");
  return UpdateCheckError::Failed;
}

}  // namespace crossdesk
