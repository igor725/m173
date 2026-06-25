#include "commands/handler.h"
#include "config/config.h"
#include "entity/manager.h"
#include "network/clientloop.h"
#include "network/protover.h"
#include "platform/platform.h"
#include "recipes/crafting/recipe.h"
#include "runmanager/runmanager.h"
#include "script/script.h"
#include "world/world.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sockpp/error.h>
#include <sockpp/tcp_acceptor.h>
#include <spdlog/spdlog.h>

namespace {
constexpr const char* LOCKFILE = "./server.lock";
}

int main(int argc, char* argv[]) {
  Platform::RegisterCtrlCHandler([]() {
    std::cout << "\r";
    RunManager::stop();
  });

  if (std::filesystem::exists(LOCKFILE)) {
    spdlog::warn("***************************************");
    spdlog::warn("Oh no! Something bad happened since {} file is still present!", LOCKFILE);
    spdlog::warn("Your server may misbehave because of that.");
    spdlog::warn("This warning usually means that you closed the server by terminating the process, which is not good at all.");
    spdlog::warn("This way you could loose some data, or the whole world in worst case scenario!");
    spdlog::warn("Please finish the server's work using Ctrl+C combination or /stop command.");
    spdlog::warn("***************************************");
    try {
      std::filesystem::remove(LOCKFILE);
    } catch (std::filesystem::filesystem_error& ex) {
      RunManager::stop();
      spdlog::critical("Failed to remove {} file!", LOCKFILE);
      spdlog::warn("Probably you have another instance of the same server running.");
      return 1;
    }
  }

  std::ofstream locker(LOCKFILE);
  if (!locker.is_open()) {
    spdlog::error("Failed to open {} file!", LOCKFILE);
    return 2;
  }

  spdlog::info("Initializing scripting engine...");
  accessScript().registerDirectory("./scripts/");

  spdlog::info("Initializing libraries...");
  Command::regAll(); // todo move it somewhere
  sockpp::initialize();
  (void)accessConfig();
  (void)accessWorld();
  {
    auto& lvl    = accessConfig().getItem("logging.level");
    auto  spdlvl = spdlog::level::from_str(lvl.getValue<const char*>());
    if (spdlvl == spdlog::level::off) spdlog::warn("Further logging was disabled by config!");
    spdlog::set_level(spdlvl);
  }

  // All the built in recipes being initialized before the main() gets called
  spdlog::info("Loaded {} crafting recipes", CraftingRecipe::getCount());
  spdlog::info("Creating the connection acceptor server loop...");
  std::thread acceptThread([]() {
    Platform::SetCurrentThreadName("TCP acceptor");

    auto& port  = accessConfig().getItem("bind.port");
    auto& qsize = accessConfig().getItem("bind.queue_size");

    const auto nport = port.getValue<uint32_t>();

    switch (Packet::getProtoVersion()) {
      case 14: {
        spdlog::info("Using: beta 1.7 protocol #14");
        if (nport != 25565) {
          spdlog::warn("Minecraft Beta 1.7.3 does not really support custom server"
                       "ports, you should change it only if you know what you're doing.");
        }
      } break;
      case 17: {
        spdlog::info("Using: experimental beta 1.8 protocol #17");
      } break;
    }

    sockpp::error_code   ec;
    sockpp::tcp_acceptor server(nport, qsize.getValue<uint32_t>(), ec);

    if (ec) {
      spdlog::error("Failed to spawn server instance: {}", ec.message());
      RunManager::stop();
      return;
    } else {
      server.set_non_blocking(true);
      spdlog::info("Server now listening connections on *:{}", nport);
    }

    while (RunManager::isRunning()) {
      sockpp::inet_address addr;

      if (auto ares = server.accept(&addr)) {
        auto sock = ares.release();
        sock.set_non_blocking(false);
        spdlog::trace("New connection from {}", addr.to_string());

        ClientLoop reader(std::move(sock), addr);
      } else if (ares.is_error()) {
        spdlog::error("Failed to accept incoming connection: ", ares.error_message());
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  std::thread console([]() {
    Platform::SetCurrentThreadName("Console reader");
    spdlog::info("Type \"stop\" or press Ctrl-C to stop the server");

    while (RunManager::isRunning()) {
      if (!std::cin) break;

      std::wstring command, out;
      std::getline(std::wcin, command);
      if (command.empty()) continue;

      if (!accessCommandHandler().execute(nullptr, command, out)) {
        out = std::format(L"Command execution failed: {}", out);
      }

      for (auto it = out.begin(); it != out.end();) {
        if (*it == L'\u00a7') {
          it += std::min(std::ptrdiff_t(2), std::distance(it, out.end()));
          continue;
        }

        std::wcout << *it;
        ++it;
      }

      // Sadly, there's no multiplatform way to print wide chars with spdlog
      if (!out.empty()) std::wcout << std::endl;
    }
  });
  console.detach();

  // We don't really need main thread to do something, so just waiting til acceptor finishes to destroy the rest
  acceptThread.join();
  spdlog::info("Finishing the World routines...");
  accessWorld().finish();
  spdlog::info("Finishing the EntityManager routines...");
  Entities::Access::manager().finish();
  spdlog::info("No issues found, closing the process now...");

  locker.close();
  try {
    std::filesystem::remove(LOCKFILE);
  } catch (std::filesystem::filesystem_error& ex) {
    spdlog::warn("Failed to remove {} file for some reason!", LOCKFILE);
    spdlog::warn("The next server run will be followed by warning");
    return 1;
  }

  return 0;
}
