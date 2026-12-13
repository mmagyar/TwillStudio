#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace twill::vita {

FILE* open_saved_file(const std::string& path, std::string* opened_path = nullptr);
bool write_saved_file(const std::string& path, const std::vector<uint8_t>& data);
bool remove_saved_file(const std::string& path);
std::string recovered_name(const std::string& folder, const std::string& entry);

}
