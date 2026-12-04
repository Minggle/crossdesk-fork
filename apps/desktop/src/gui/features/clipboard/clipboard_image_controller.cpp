#include "clipboard_controller.h"

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>

#include <shared_mutex>
#include <utility>
#include <vector>

#include "clipboard.h"
#include "clipboard_image_protocol.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {
namespace {

bool ConnectedImageViewer(const gui_detail::RemoteSession& session) {
  return !session.closing_ && session.peer_ && session.clipboard_sync_enabled_ &&
         session.connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
}

}  // namespace

struct ClipboardController::ImageSession {
  std::weak_ptr<PeerEventHandler> events;
  std::weak_ptr<gui_detail::RemoteSession> viewer;
  bool controlling = false;
  std::mutex receive_mutex;
  clipboard_image::Assembler assembler;
};

bool ClipboardController::ImageSessionActive(
    const std::string& remote, const std::shared_ptr<ImageSession>& session) {
  if (!session || !sync_generation_.load() ||
      !events_enabled_.load(std::memory_order_acquire) ||
      owner_.unattended_host_) {
    return false;
  }
  const auto events = session->events.lock();
  if (!events || !events->DataAllowed()) return false;
  if (session->controlling) {
    const auto viewer = session->viewer.lock();
    if (!viewer || viewer->closing_ || owner_.FindRemoteSession(remote) != viewer ||
        viewer->peer_events_ != events) {
      return false;
    }
  } else if (!owner_.IsAuthorizedController(remote) ||
             owner_.ControllerEvents(remote) != events) {
    return false;
  }
  std::lock_guard lock(image_sessions_mutex_);
  const auto found = image_sessions_.find(remote);
  return found != image_sessions_.end() && found->second == session;
}

void ClipboardController::SetImageSupport(const std::string& remote,
                                          PeerEventHandler* source,
                                          bool supported) {
#ifndef __OHOS__
  if (!events_enabled_.load(std::memory_order_acquire) || owner_.unattended_host_) {
    return;
  }
  const auto viewer = owner_.FindRemoteSession(remote);
  const auto events = viewer ? viewer->peer_events_ : owner_.ControllerEvents(remote);
  if (!events || events.get() != source || !events->DataAllowed()) return;

  std::lock_guard lock(image_sessions_mutex_);
  if (!events_enabled_.load(std::memory_order_relaxed)) return;
  auto& slot = image_sessions_[remote];
  if (supported && slot && slot->events.lock() == events) return;
  if (!supported) {
    image_sessions_.erase(remote);
    return;
  }
  auto session = std::make_shared<ImageSession>();
  session->events = events;
  session->viewer = viewer;
  session->controlling = static_cast<bool>(viewer);
  slot = std::move(session);
#endif
}

void ClipboardController::ReceiveImage(const char* data, size_t size,
                                       const std::string& remote,
                                       PeerEventHandler* source) {
#ifndef __OHOS__
  if (!data || size == 0 || !events_enabled_.load(std::memory_order_acquire)) {
    return;
  }
  std::shared_ptr<ImageSession> session;
  {
    std::lock_guard lock(image_sessions_mutex_);
    const auto found = image_sessions_.find(remote);
    if (found != image_sessions_.end()) session = found->second;
  }
  if (!ImageSessionActive(remote, session) ||
      session->events.lock().get() != source) {
    return;
  }

  std::string completed_png;
  {
    std::lock_guard lock(session->receive_mutex);
    completed_png = session->assembler.Receive(std::string_view(data, size));
  }
  if (completed_png.empty()) return;

  const auto viewer = session->controlling ? session->viewer.lock() : nullptr;
  if (session->controlling && (!viewer || !viewer->clipboard_allowed_.load())) {
    return;
  }
  const uint64_t generation = viewer ? viewer->input_generation_.load() : 0;
  const std::weak_ptr<ImageSession> weak = session;
  auto allowed = [this, remote, weak] {
    return ImageSessionActive(remote, weak.lock());
  };
  {
    std::lock_guard lock(pending_mutex_);
    if (!events_enabled_.load(std::memory_order_relaxed)) return;
    pending_remote_image_ = PendingImage{
        std::move(completed_png),
        session->controlling ? remote : std::string{},
        viewer,
        generation,
        std::move(allowed)};
  }

  SDL_Event event{};
  event.type = event_type_;
  if (event_type_ != 0 && !SDL_PushEvent(&event)) {
    LOG_WARN("Failed to wake SDL loop for remote clipboard image: {}",
             SDL_GetError());
  }
#endif
}

void ClipboardController::ApplyPendingImage() {
#ifndef __OHOS__
  std::optional<PendingImage> pending;
  {
    std::lock_guard lock(pending_mutex_);
    pending.swap(pending_remote_image_);
  }
  if (!pending) return;

  if (!pending->remote_id.empty()) {
    auto props = owner_.FindRemoteSession(pending->remote_id);
    if (!props || props != pending->session.lock() ||
        !props->clipboard_allowed_.load() ||
        props->input_generation_.load() != pending->generation) {
      return;
    }
  }
  if (pending->allowed && !pending->allowed()) return;

  SetLocalImageWithoutSync(std::move(pending->png));
#endif
}

bool ClipboardController::SetLocalImageWithoutSync(std::string png_data) {
#ifndef __OHOS__
  ClearFileOffer();
  if (!Clipboard::SetImagePng(png_data)) {
    LOG_ERROR("Failed to write clipboard image ({} bytes)", png_data.size());
    return false;
  }

  last_image_hash_ = clipboard_image::HashBytes(png_data);
  last_image_size_ = png_data.size();
  last_text_.clear();
  last_files_.clear();
  local_files_ = false;
  pending_text_devices_.clear();
  deferred_file_session_.reset();
  deferred_local_image_.clear();
  deferred_image_session_.reset();
  ++clipboard_revision_;
  const uint64_t change = Clipboard::ChangeCount();
  if (change != 0) sampled_change_ = change;
  SendLocalFiles(true);
  return true;
#else
  return false;
#endif
}

void ClipboardController::ClearImageState() {
  last_image_hash_ = 0;
  last_image_size_ = 0;
  deferred_local_image_.clear();
  deferred_image_session_.reset();
}

void ClipboardController::StopImages() {
  {
    std::lock_guard lock(image_sessions_mutex_);
    image_sessions_.clear();
  }
  {
    std::lock_guard lock(pending_mutex_);
    pending_remote_image_.reset();
  }
  ClearImageState();
}

void ClipboardController::SendImageToPeers(const std::string& png_data) {
#ifndef __OHOS__
  if (!clipboard_image::ValidPng(png_data)) {
    LOG_WARN("Ignore invalid or oversized local clipboard image: {} bytes",
             png_data.size());
    return;
  }

  std::vector<std::pair<std::string, std::shared_ptr<ImageSession>>> sessions;
  {
    std::lock_guard lock(image_sessions_mutex_);
    sessions.reserve(image_sessions_.size());
    for (const auto& entry : image_sessions_) sessions.push_back(entry);
  }

  uint32_t transfer_id = ++next_image_transfer_id_;
  if (transfer_id == 0) transfer_id = ++next_image_transfer_id_;

  for (const auto& [remote, session] : sessions) {
    if (!ImageSessionActive(remote, session)) {
      std::lock_guard lock(image_sessions_mutex_);
      const auto found = image_sessions_.find(remote);
      if (found != image_sessions_.end() && found->second == session) {
        image_sessions_.erase(found);
      }
      continue;
    }

    if (session->controlling) {
      const auto viewer = session->viewer.lock();
      if (!viewer || !ConnectedImageViewer(*viewer)) continue;
      if (!viewer->clipboard_allowed_.load()) {
        if (viewer->stream_window_open_ && viewer->last_focused_stream_ &&
            viewer->control_mouse_) {
          deferred_image_session_ = viewer;
          deferred_local_image_ = png_data;
        }
        continue;
      }

      const bool sent = clipboard_image::SendImage(
          png_data, transfer_id, [this, &remote, &session, &viewer](const std::string& frame) {
            if (!ImageSessionActive(remote, session)) return false;
            std::shared_lock lock(owner_.remote_sessions_mutex_);
            return ConnectedImageViewer(*viewer) &&
                   MiniRtcSendReliableDataFrame(viewer->peer_, frame.data(),
                                                frame.size(),
                                                kClipboardImageStream) == 0;
          });
      if (!sent) {
        LOG_WARN("Failed to send clipboard image to remote host {}", remote);
      }
    } else {
      const bool sent = clipboard_image::SendImage(
          png_data, transfer_id, [this, &remote, &session](const std::string& frame) {
            return ImageSessionActive(remote, session) &&
                   owner_.SendControllerData(remote, frame.data(), frame.size(),
                                             kClipboardImageStream) == 0;
          });
      if (!sent) {
        LOG_WARN("Failed to send clipboard image to controller {}", remote);
      }
    }
  }
#endif
}

void ClipboardController::SendDeferredLocalImage() {
#ifndef __OHOS__
  if (deferred_local_image_.empty()) return;
  const auto viewer = deferred_image_session_.lock();
  if (!viewer) {
    deferred_local_image_.clear();
    return;
  }

  std::string remote_id;
  {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    const auto current = owner_.remote_sessions_.find(viewer->remote_id_);
    if (current == owner_.remote_sessions_.end() || current->second != viewer ||
        !ConnectedImageViewer(*viewer) || !viewer->stream_window_open_ ||
        !viewer->last_focused_stream_ || !viewer->control_mouse_) {
      deferred_image_session_.reset();
      deferred_local_image_.clear();
      return;
    }
    if (!viewer->clipboard_allowed_.load()) return;
    remote_id = viewer->remote_id_;
  }

  std::shared_ptr<ImageSession> session;
  {
    std::lock_guard lock(image_sessions_mutex_);
    const auto found = image_sessions_.find(remote_id);
    if (found != image_sessions_.end()) session = found->second;
  }
  if (!ImageSessionActive(remote_id, session)) {
    deferred_image_session_.reset();
    deferred_local_image_.clear();
    return;
  }

  uint32_t transfer_id = ++next_image_transfer_id_;
  if (transfer_id == 0) transfer_id = ++next_image_transfer_id_;
  const bool sent = clipboard_image::SendImage(
      deferred_local_image_, transfer_id,
      [this, &remote_id, &session, &viewer](const std::string& frame) {
        if (!ImageSessionActive(remote_id, session)) return false;
        std::shared_lock lock(owner_.remote_sessions_mutex_);
        return ConnectedImageViewer(*viewer) &&
               MiniRtcSendReliableDataFrame(viewer->peer_, frame.data(),
                                            frame.size(),
                                            kClipboardImageStream) == 0;
      });
  if (!sent) {
    LOG_WARN("Failed to send deferred clipboard image to remote host {}", remote_id);
    return;
  }
  deferred_image_session_.reset();
  deferred_local_image_.clear();
#endif
}

}  // namespace crossdesk
