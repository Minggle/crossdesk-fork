/*
 * @Author: DI JUNKUN
 * @Date: 2025-11-11
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#include "version_checker.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "rd_log.h"
#include "linux_update_download.h"
#ifndef __OHOS__
#include "updater/update_core.h"
#include "updater/update_platform.h"
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace crossdesk {

namespace {

constexpr const char* kCustomReleasesApiHost = "https://api.github.com";
constexpr const char* kCustomReleasesApiPath =
    "/repos/Minggle/crossdesk-fork/releases/latest";
constexpr const char* kCustomReleasesFallbackUrl =
    "https://github.com/Minggle/crossdesk-fork/releases/latest";
constexpr const char* kCustomRepoUrlPrefix =
    "https://github.com/Minggle/crossdesk-fork/";

void LogHttpError(const httplib::Result& result) {
  LOG_WARN("Failed to fetch custom release metadata: error={}, message={}",
           static_cast<int>(result.error()), httplib::to_string(result.error()));
  // The 0.22 header used on Win32 has neither the version-number macro
  // nor the per-request OpenSSL diagnostics.
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(CPPHTTPLIB_VERSION_NUM)
  LOG_WARN("custom release SSL error={}, OpenSSL error={}", result.ssl_error(),
           result.ssl_openssl_error());
#endif
}

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(__linux__)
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

void ConfigureLinuxCaCerts(httplib::Client* cli) {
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

  if (ca_file.empty() && ca_dir.empty()) {
    LOG_WARN("No Linux CA bundle found for release check; relying on OpenSSL defaults");
    return;
  }

  cli->set_ca_cert_path(ca_file, ca_dir);
  LOG_DEBUG("Configured release check TLS CA bundle: file={}, dir={}",
            ca_file.empty() ? "<none>" : ca_file,
            ca_dir.empty() ? "<none>" : ca_dir);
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
  if (!proxy.valid) return UpdateCheckError::Failed;
  if (proxy.url.empty()) return CheckUpdate();
  std::string body;
  const auto result = GetViaProxy(
      proxy, std::string(kCustomReleasesApiHost) + kCustomReleasesApiPath,
      true, 15, [&](const char* bytes, size_t n) {
        if (n > 1024 * 1024 - body.size()) return false;
        body.append(bytes, n);
        return true;
      });
  if (result.ok) return ParseCustomRelease(body);
  LOG_WARN("Proxied custom release check failed: CONNECT={} HTTP={}",
           result.connect_status, result.status);
  return result.certificate_error ? UpdateCheckError::CertificateVerification
                                  : UpdateCheckError::Failed;
}

UpdateCheckResult CheckUpdate() {
  httplib::Client cli(kCustomReleasesApiHost);
  cli.set_connection_timeout(5);
  cli.set_read_timeout(5);
  cli.set_write_timeout(5);
  cli.set_max_timeout(std::chrono::seconds(15));
  cli.set_follow_location(true);

#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(__linux__)
  ConfigureLinuxCaCerts(&cli);
#endif

  const httplib::Headers headers = {
      {"User-Agent", "CrossDesk-Custom"},
      {"Accept", "application/vnd.github+json"},
  };

  auto res = cli.Get(kCustomReleasesApiPath, headers);
  if (!res) {
    LogHttpError(res);
    if (res.error() == httplib::Error::SSLServerVerification ||
        res.error() == httplib::Error::SSLServerHostnameVerification) {
      return UpdateCheckError::CertificateVerification;
    }
    return UpdateCheckError::Failed;
  }
  if (res->status == 404) {
    LOG_INFO("No published GitHub release found yet at {}", kCustomReleasesApiPath);
    return UpdateCheckError::Failed;
  }
  if (res->status != 200) {
    LOG_WARN("Failed to fetch custom release metadata: HTTP status={}", res->status);
    return UpdateCheckError::Failed;
  }

  return ParseCustomRelease(res->body);
}

}  // namespace crossdesk
