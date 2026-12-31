#pragma once
#include "logger.h"
#include <fstream>
#include <string>

inline bool pfcWdGlobalProfile(std::istream& input)
{
    std::string line;
    bool enabled = false;
    while (std::getline(input, line))
    {
        auto comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        auto separator = line.find('=');
        if (separator == std::string::npos) continue;
        auto trim = [](std::string value) {
            auto first = value.find_first_not_of(" \t\r");
            if (first == std::string::npos) return std::string();
            return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
        };
        if (trim(line.substr(0, separator)) == "SONIC_PFC_WD_FW_OFFLOAD")
            enabled = trim(line.substr(separator + 1)) == "1";
    }
    return enabled;
}

inline bool pfcWdGlobalProfileFile(const std::string& path)
{
    std::ifstream input(path);
    if (!input.is_open())
    {
        SWSS_LOG_WARN("Failed to open %s. Using software PFC watchdog.", path.c_str());
        return false;
    }
    return pfcWdGlobalProfile(input);
}
