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

namespace {

using namespace std::chrono_literals;

constexpr const char* kCustomReleasesApiHost = "https://api.github.com";
constexpr const char* kCustomReleasesApiPath =
    "/repos/Minggle/crossdesk-fork/releases/latest";
constexpr const char* kCustomReleasesFallbackUrl =
    "https://github.com/Minggle/crossdesk-fork/releases/latest";
constexpr const char* kCustomRepoUrlPrefix =
    "https://github.com/Minggle/crossdesk-fork/";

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

bool EndsWith(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool MatchesCurrentPlatformAsset(const std::string& name) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#if CROSSDESK_PORTABLE
  return name.find("win-x64-portable") != std::string::npos && EndsWith(name, ".zip");
#else
  return name.find("win-x64") != std::string::npos && EndsWith(name, ".exe");
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  return name.find("macos-arm64") != std::string::npos && EndsWith(name, ".pkg");
#else
  return name.find("macos-x64") != std::string::npos && EndsWith(name, ".pkg");
#endif
#elif defined(__linux__) && !defined(__OHOS__)
#if defined(__aarch64__)
  return name.find("crossdesk-linux-arm64") != std::string::npos && EndsWith(name, ".deb");
#elif defined(__x86_64__)
  return name.find("crossdesk-linux-amd64") != std::string::npos && EndsWith(name, ".deb");
#else
  (void)name;
  return false;
#endif
#else
  (void)name;
  return false;
#endif
}

std::string ResolveCustomDownloadUrl(const nlohmann::json& release) {
  if (release.contains("assets") && release["assets"].is_array()) {
    for (const auto& asset : release["assets"]) {
      if (!asset.is_object()) continue;
      const auto name_it = asset.find("name");
      const auto url_it = asset.find("browser_download_url");
      if (name_it != asset.end() && name_it->is_string() &&
          url_it != asset.end() && url_it->is_string()) {
        const auto& name = name_it->get_ref<const std::string&>();
        const auto& url = url_it->get_ref<const std::string&>();
        if (MatchesCurrentPlatformAsset(name) &&
            url.rfind(kCustomRepoUrlPrefix, 0) == 0) {
          return url;
        }
      }
    }
  }
  const auto html_it = release.find("html_url");
  if (html_it != release.end() && html_it->is_string()) {
    const auto& html_url = html_it->get_ref<const std::string&>();
    if (html_url.rfind(kCustomRepoUrlPrefix, 0) == 0) {
      return html_url;
    }
  }
  return kCustomReleasesFallbackUrl;
}

UpdateCheckResult ParseCustomRelease(const std::string& body) {
  try {
    const auto release = nlohmann::json::parse(body);
    if (!release.is_object()) {
      return UpdateCheckError::Failed;
    }
    const std::string tag = release.contains("tag_name") && release["tag_name"].is_string()
                                ? release["tag_name"].get<std::string>()
                                : std::string{};
    if (tag.empty()) {
      return UpdateCheckError::Failed;
    }
    const std::string name = release.contains("name") && release["name"].is_string()
                                 ? release["name"].get<std::string>()
                                 : tag;
    const std::string notes = release.contains("body") && release["body"].is_string()
                                  ? release["body"].get<std::string>()
                                  : std::string{};
    std::string date;
    if (release.contains("published_at") && release["published_at"].is_string()) {
      const auto published = release["published_at"].get<std::string>();
      if (published.size() >= 10) date = published.substr(0, 10);
    }

    auto info = ParseVersionInfo(nlohmann::json{
        {"version", tag},
        {"releaseName", name},
        {"releaseNotes", notes},
        {"releaseDate", date},
    });
    if (!info) {
      LOG_WARN("Custom GitHub release tag '{}' is not a valid version", tag);
      return UpdateCheckError::Failed;
    }
    info->download_url = ResolveCustomDownloadUrl(release);
    LOG_INFO("Fetched custom release: latest_version={}, releaseDate={}, url={}",
             info->version, info->release_date, info->download_url);
    return std::move(*info);
  } catch (const std::exception& e) {
    LOG_WARN("Failed to parse custom release metadata: {}", e.what());
    return UpdateCheckError::Failed;
  }
}

}  // namespace

UpdateCheckResult CheckUpdateViaProxy(const HttpProxyRoute& proxy) {
  if (!proxy.valid || !InitializeCurl()) return UpdateCheckError::Failed;
  using Clock = std::chrono::steady_clock;
  const auto url = std::string(kCustomReleasesApiHost) + kCustomReleasesApiPath;
  const auto deadline = Clock::now() + 15s;
  for (int attempt = 1; attempt <= 2; ++attempt) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::seconds>(deadline - Clock::now());
    if (remaining < 1s) break;
    const auto timeout = attempt == 1 ? 8s : remaining;
    std::string body;
    auto request = MakeHttpsRequest(proxy, url, true, static_cast<long>(timeout.count()));
    auto* c = request.get();
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, "Accept: application/vnd.github+json"),
        curl_slist_free_all);
    if (!c || !headers ||
        curl_easy_setopt(c, CURLOPT_USERAGENT, "CrossDesk-Custom") != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, AppendManifest) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &body) != CURLE_OK) {
      LOG_WARN("Cannot configure custom release request");
      return UpdateCheckError::Failed;
    }
#if defined(__linux__) && !defined(__OHOS__)
    if (!ConfigureLinuxCaCerts(c)) return UpdateCheckError::CertificateVerification;
#endif

    const auto code = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (code == CURLE_OK && status == 200) return ParseCustomRelease(body);
    if (status == 404) {
      LOG_INFO("No published GitHub release found yet at {}", kCustomReleasesApiPath);
      return UpdateCheckError::Failed;
    }

    LogRequestFailure(c, attempt, code, status, body.size());
    if (code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT_BADFILE) {
      return UpdateCheckError::CertificateVerification;
    }
    curl_off_t retry_after = 0;
    curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &retry_after);
    if (attempt == 2 || retry_after > 0 || !CanRetryVersionRequest(code, status)) break;
    std::this_thread::sleep_for(250ms);
  }
  return UpdateCheckError::Failed;
}

UpdateCheckResult CheckUpdate() { return CheckUpdateViaProxy({}); }

}  // namespace crossdesk
