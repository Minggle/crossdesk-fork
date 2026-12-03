#ifndef CROSSDESK_ACCOUNT_CLIENT_H
#define CROSSDESK_ACCOUNT_CLIENT_H

#include <chrono>
#include <deque>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace crossdesk {
// Network callbacks only enqueue replies. State, persistence and actions belong
// to the UI thread. Generation-prefixed request IDs discard prior-server replies.
class AccountClient {
 public:
  using json = nlohmann::json;
  using Clock = std::chrono::steady_clock;
  struct State {
    std::string username, token, error, notice;
    json devices = json::array();
    bool busy = false, remember = false, connected = false;
  } state;
  std::string scope, local_device;
  uint64_t revision = 0;
  bool save_pending = false;

  bool Configure(std::string server, std::string device, bool connected) {
    if (server.empty()) connected = false;
    const bool changed = scope != server || (!device.empty() && !local_device.empty() && local_device != device);
    if (changed) {
      scope = std::move(server); local_device = std::move(device);
      state = {}; pending_ = {}; outgoing_.clear(); connect_.reset(); ++generation_;
      save_pending = false;
      ++revision;
    } else if (!device.empty()) local_device = std::move(device);
    if (state.connected != connected) {
      state.connected = connected;
      if (!connected) { state.busy = false; pending_ = {}; outgoing_.clear(); connect_.reset(); }
      ++revision;
      if (connected && !state.token.empty()) Request("resume");
    }
    return changed;
  }
  void SetError(std::string code) {
    state.error = std::move(code);
    state.notice.clear();
    ++revision;
  }
  bool Request(const std::string& action, json fields = json::object()) {
    if (state.busy) return false;
    if (!state.connected) { state.error = "disconnected"; ++revision; return false; }
    const auto id = std::to_string(generation_) + ":" + std::to_string(++sequence_);
    fields["type"] = "account_request"; fields["action"] = action; fields["request_id"] = id;
    if (action != "register" && action != "login") fields["token"] = state.token;
    pending_ = {{"id", id}, {"action", action}};
    outgoing_.push_back(std::move(fields)); state.busy = true; state.error.clear(); state.notice.clear();
    deadline_ = Clock::now() + std::chrono::seconds(20); ++revision;
    return true;
  }
  json TakeRequest() {
    if (outgoing_.empty()) return nullptr;
    auto result = std::move(outgoing_.front()); outgoing_.pop_front(); return result;
  }
  void Receive(const json& reply) {
    std::lock_guard lock(mutex_);
    if (replies_.size() < 16) replies_.push_back(reply);
  }
  void Failed() { state.busy = false; pending_ = {}; state.error = "disconnected"; ++revision; }
  void Tick(Clock::time_point now = Clock::now()) {
    std::deque<json> replies;
    { std::lock_guard lock(mutex_); replies.swap(replies_); }
    for (const auto& reply : replies) {
      try {
        if (!state.busy || reply.value("request_id", "") != pending_.value("id", "")) continue;
        const auto action = pending_.value("action", "");
        state.busy = false; pending_ = {}; ++revision;
        if (!reply.value("ok", false)) {
          state.error = reply.value("error", "service_unavailable");
          if (state.error == "session_expired") ClearLogin();
          continue;
        }
        if (reply.contains("user")) state.username = reply.at("user").at("username").get<std::string>();
        if (reply.contains("token")) { state.token = reply.at("token").get<std::string>(); save_pending = true; }
        if (reply.contains("devices") && reply["devices"].is_array()) state.devices = reply["devices"];
        if (action == "login" || action == "register" || action == "resume") Request("list");
        if (action == "connect") connect_ = {reply.at("device_id"), reply.at("ticket")};
        if (action == "logout" || action == "password") {
          ClearLogin(); state.notice = action == "password" ? "password_changed" : "logged_out";
        }
        if (action == "unbind") state.notice = "unbound";
      } catch (const json::exception&) { state.error = "invalid_response"; state.busy = false; ++revision; }
    }
    if (state.busy && now >= deadline_) { state.busy = false; pending_ = {}; state.error = "timeout"; ++revision; }
  }
  std::optional<std::pair<std::string, std::string>> TakeConnection() {
    auto result = std::move(connect_); connect_.reset(); return result;
  }
 private:
  void ClearLogin() { state.username.clear(); state.token.clear(); state.devices = json::array(); save_pending = true; connect_.reset(); }
  uint64_t generation_ = 0, sequence_ = 0;
  json pending_;
  Clock::time_point deadline_{};
  std::deque<json> outgoing_, replies_;
  std::mutex mutex_;
  std::optional<std::pair<std::string, std::string>> connect_;
};
}  // namespace crossdesk
#endif
