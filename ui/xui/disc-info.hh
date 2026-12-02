//
// Xbox disc image inspection
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
#pragma once
#include <cstdint>
#include <string>

struct DiscInfo {
    bool valid = false;     // Is an Xbox game disc image
    uint64_t offset = 0;    // Where the game partition starts in the file
    uint32_t title_id = 0;  // 0 when the disc has no certificate
    std::string title;      // From the certificate, else the file name
};

// Returns false when the file cannot be read or is not an Xbox disc image.
bool ReadDiscInfo(const char *path, DiscInfo *info);
