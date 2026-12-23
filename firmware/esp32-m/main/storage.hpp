/* microSD card: mounting, small files and the configuration */
#pragma once
#include <functional>
#include <string>
#include <vector>
#include "config.hpp"

#define SD_ROOT "/sdcard"

struct SdInfo {
    bool mounted = false;
    const char *type = "none";
    uint64_t bytes = 0;
};

void storage_begin();                       // SPI bus and card; before the ADC is used
const SdInfo &storage_info();

// Turns a name from the web into a path on the card. False for anything that
// could leave the card's root folder.
bool storage_path(const std::string &name, std::string &path);
bool storage_exists(const char *name);      // "index.html"
std::string storage_read(const char *name, size_t max);     // "" if missing or larger
// Whole new content or the old one, never half of it
bool storage_write(const char *name, const std::string &data);
bool storage_replace(const std::string &from, const std::string &to);   // full paths
void storage_append(const char *name, const std::string &line, const char *header = nullptr);
struct SdFile { std::string name; long size; };
std::vector<SdFile> storage_list();

// The configuration in use. A copy, safe from any task.
Config config_get();
void config_load();
// False: the card or config.json could not be used, and the pump must stay off
bool config_usable();
const char *config_problem();
std::string config_apply(JsonVariantConst doc);     // merge, save; "" or what is wrong
bool config_store(const Config &c);
void config_reset();
