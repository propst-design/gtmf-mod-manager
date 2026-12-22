#pragma once
#include <string>
#include <vector>

namespace gtmf::proc {

std::vector<std::string> get_running_game_processes();
bool is_game_running();

} // namespace gtmf::proc
