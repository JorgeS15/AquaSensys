/* Unpacks a .zip (the web UI) onto the card: all of it, checked, or nothing */
#pragma once
#include <string>
#include <vector>

// "" or what is wrong. files: the names written.
std::string zip_install(const std::string &zip_path, std::vector<std::string> &files);
