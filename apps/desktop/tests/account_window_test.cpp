#include "crossdesk_ui.h"
#include "slint_render_test_platform.h"
#include <filesystem>
#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
  auto platform = std::make_unique<RenderTestPlatform>();
  auto* backend = platform.get();
  slint::platform::set_platform(std::move(platform));
  auto window = crossdesk::ui::AccountWindow::create();
  window->window().set_size(slint::LogicalSize({700, 620}));
  window->set_server("127.0.0.1:9099");
  window->set_local_id("100000001");
  window->set_connected(true);
  window->show();
  auto& screen = *backend->adapter;
  auto capture = [&](const char* name) {
    screen.Settle();
    if (argc < 2) return;
    std::filesystem::create_directories(argv[1]);
    std::ofstream file(std::filesystem::path(argv[1]) / name, std::ios::binary);
    file << "P6\n" << screen.extent.width << ' ' << screen.extent.height << "\n255\n";
    for (auto p : screen.pixels) { file.put(p.r); file.put(p.g); file.put(p.b); }
  };
  capture("account-login.ppm");
  window->set_username("test-owner");
  auto devices = std::make_shared<slint::VectorModel<crossdesk::ui::AccountDevice>>();
  devices->push_back({"100000001", "本机", "linux", true, true});
  devices->push_back({"100000002", "办公室电脑", "windows", true, false});
  devices->push_back({"100000003", "家里的电脑", "macos", false, false});
  window->set_devices(devices);
  capture("account-devices.ppm");
  window->set_message("设备已关联其他账号，请先在原账号解除关联。");
  capture("account-conflict.ppm");
  window->window().set_size(slint::LogicalSize({580, 520}));
  capture("account-compact.ppm");
  window->hide();
  std::cout << "PASS account window render at default and minimum sizes\n";
}
