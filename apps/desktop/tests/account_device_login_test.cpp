#include "account_device_login.h"
#include <openssl/evp.h>
#include <iostream>
#include <stdexcept>

using namespace crossdesk::mobile_controller;
using json = nlohmann::json;
int main() {
  auto expect = [](bool ok, const char* why) { if (!ok) throw std::runtime_error(why); };
  DeviceTrustIdentity identity(DeviceTrustIdentity::GeneratePrivateKey());
  AccountDeviceLogin login;
  auto exchange = [&](MiniRtcSignalExchangeStage stage, const json& request) {
    const auto text = request.dump(); char output[4096]{};
    auto size = login.Exchange(stage, text.data(), text.size(), output, sizeof(output), identity);
    return std::make_pair(size, size > 0 ? json::parse(output, output + size) : json());
  };
  auto request = exchange(MiniRtcSignalExchangeStage::PrepareLogin, {{"type", "login"}, {"user_id", "000000001@Ab1234"}, {"reconnect_token", "old"}});
  expect(request.first > 0 && request.second["user_id"] == "000000001" && !request.second.contains("reconnect_token"), "legacy password not sent before challenge");
  const std::string nonce(64, 'a');
  auto proof = exchange(MiniRtcSignalExchangeStage::IncomingMessage,
      {{"type", "login_challenge"}, {"user_id", "000000001"}, {"device_key_version", 1}, {"password_required", true}, {"nonce", nonce}});
  expect(proof.first > 0 && proof.second["user_id"] == "000000001@Ab1234", "migration supplies old password after challenge");
  auto unhex = [](std::string text) {
    std::vector<unsigned char> result;
    for (size_t i = 0; i < text.size(); i += 2) result.push_back(std::stoul(text.substr(i, 2), nullptr, 16));
    return result;
  };
  auto key_bytes = unhex(identity.PublicKey());
  auto signature = unhex(proof.second["device_key"]["signature"]);
  auto* key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key_bytes.data(), key_bytes.size());
  auto* ctx = EVP_MD_CTX_new();
  const auto transcript = json::array({"crossdesk.device-login.v1", "000000001", identity.PublicKey(), nonce}).dump();
  expect(EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
      EVP_DigestVerify(ctx, signature.data(), signature.size(), reinterpret_cast<const unsigned char*>(transcript.data()), transcript.size()) == 1,
      "mobile proof verifies with server transcript");
  EVP_MD_CTX_free(ctx); EVP_PKEY_free(key);
  expect(exchange(MiniRtcSignalExchangeStage::IncomingMessage, {{"type", "login"}, {"status", "success"}, {"device_key_version", 1}}).first == 0, "signed login accepted");
  exchange(MiniRtcSignalExchangeStage::PrepareLogin, {{"type", "login"}, {"user_id", "C-000000001"}});
  expect(exchange(MiniRtcSignalExchangeStage::IncomingMessage,
      {{"type", "login_challenge"}, {"user_id", "C-000000001"}, {"device_key_version", 1}, {"password_required", false}, {"nonce", nonce}}).first > 0,
      "controller identity uses same device key");
  exchange(MiniRtcSignalExchangeStage::PrepareLogin, {{"type", "login"}, {"user_id", "000000001"}});
  expect(exchange(MiniRtcSignalExchangeStage::IncomingMessage, {{"type", "login"}, {"status", "success"}}).first < 0, "unsigned downgrade rejected");
  exchange(MiniRtcSignalExchangeStage::PrepareLogin, {{"type", "login"}, {"user_id", "000000001"}});
  expect(exchange(MiniRtcSignalExchangeStage::IncomingMessage,
      {{"type", "login_challenge"}, {"user_id", "000000099"}, {"device_key_version", 1}, {"password_required", false}, {"nonce", nonce}}).first < 0,
      "foreign identity challenge rejected");
  std::cout << "PASS mobile signed login, migration, controller proof and downgrade protection\n";
}
