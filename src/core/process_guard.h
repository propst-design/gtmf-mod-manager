#pragma once
#include <string>
#include <vector>

namespace gtmf::proc {

std::vector<std::string> get_running_game_processes();
bool is_game_running();

// Force-terminates hung starter_x64.exe / gtmf_coop_bridge.exe processes. Returns count terminated.
int terminate_game_processes();

} // namespace gtmf::proc
