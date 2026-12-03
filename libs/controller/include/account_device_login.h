#ifndef CROSSDESK_ACCOUNT_DEVICE_LOGIN_H
#define CROSSDESK_ACCOUNT_DEVICE_LOGIN_H
#include <cstring>
#include <minirtc.h>
#include <nlohmann/json.hpp>
#include "mobile_device_trust.h"

namespace crossdesk::mobile_controller {
// Reuses the securely stored mobile identity for signal login. Migration of an
// unbound legacy ID proves both possession of its password and the private key.
class AccountDeviceLogin {
 public:
  int Exchange(MiniRtcSignalExchangeStage stage, const char* data, size_t length,
      char* response, size_t capacity, const DeviceTrustIdentity& identity) noexcept {
    try {
      auto message = nlohmann::json::parse(data, data + length);
      auto output = [&](const nlohmann::json& value) {
        auto encoded = value.dump();
        if (encoded.size() > capacity) return -1;
        std::memcpy(response, encoded.data(), encoded.size());
        return static_cast<int>(encoded.size());
      };
      if (stage == MiniRtcSignalExchangeStage::PrepareLogin) {
        request_ = message; waiting_ = true; signed_ = false;
        auto login = message.at("user_id").get<std::string>();
        auto at = login.find('@'); id_ = login.substr(0, at);
        password_ = at == std::string::npos ? "" : login.substr(at + 1);
        request_["user_id"] = id_;
        request_.erase("reconnect_token"); request_.erase("reconnect_version");
        request_["device_key"] = {{"version", 1}, {"public_key", identity.PublicKey()}};
        return output(request_);
      }
      if (!waiting_) return 0;
      if (message.value("type", "") == "login_challenge") {
        if (signed_ || message.at("user_id") != id_ || message.at("device_key_version") != 1) return -1;
        auto reply = request_;
        if (message.at("password_required").get<bool>()) {
          if (password_.empty() || id_.rfind("C-", 0) == 0) return -1;
          reply["user_id"] = id_ + "@" + password_;
        }
        const auto nonce = message.at("nonce").get<std::string>();
        reply["device_key"]["nonce"] = nonce;
        reply["device_key"]["signature"] = identity.SignLogin(id_, nonce);
        DeviceTrustIdentity::ClearSecret(password_); signed_ = true;
        return output(reply);
      }
      if (message.value("type", "") == "login") {
        if (message.value("status", "") == "success" && (!signed_ || message.value("device_key_version", 0) != 1)) return -1;
        waiting_ = false; request_ = {}; DeviceTrustIdentity::ClearSecret(password_);
      }
      return 0;
    } catch (...) { return -1; }
  }
 private:
  nlohmann::json request_;
  std::string password_, id_;
  bool waiting_ = false, signed_ = false;
};
}
#endif
