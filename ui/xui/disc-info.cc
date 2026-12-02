//
// Xbox disc image inspection: finds the game partition and reads the
// title ID and title name from default.xbe, without booting anything.
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "common.hh"
#include "disc-info.hh"
#include <cstring>
#include <filesystem>
#include <vector>

static constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
static constexpr size_t kMagicLen = 20;
static constexpr uint64_t kSector = 2048;
static constexpr uint64_t kVolumeDescriptor = 32 * kSector;
// A full copy of a retail disc starts with a video partition; the game
// partition (what xemu boots) begins here.
static constexpr uint64_t kRedumpGameOffset = 0x18300000;

static bool ReadAt(FILE *f, uint64_t off, void *buf, size_t len)
{
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) {
        return false;
    }
    return fread(buf, 1, len, f) == len;
}

static uint16_t Le16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static uint32_t Le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Walk the root directory (a binary tree of entries) looking for a file.
static bool FindInRoot(const std::vector<uint8_t> &dir, const char *wanted,
                       uint32_t *sector, uint32_t *size)
{
    std::vector<uint32_t> todo = { 0 };
    int visited = 0;
    size_t wanted_len = strlen(wanted);

    while (!todo.empty() && visited++ < 8192) {
        size_t o = (size_t)todo.back() * 4;
        todo.pop_back();
        if (o + 14 > dir.size()) {
            continue;
        }
        const uint8_t *e = &dir[o];
        uint16_t left = Le16(e), right = Le16(e + 2);
        if (left == 0xFFFF) {
            continue; // Unused space
        }
        uint8_t name_len = e[13];
        if (o + 14 + name_len <= dir.size() && name_len == wanted_len &&
            g_ascii_strncasecmp((const char *)e + 14, wanted, name_len) == 0) {
            *sector = Le32(e + 4);
            *size = Le32(e + 8);
            return true;
        }
        if (left) {
            todo.push_back(left);
        }
        if (right) {
            todo.push_back(right);
        }
    }
    return false;
}

bool ReadDiscInfo(const char *path, DiscInfo *info)
{
    *info = DiscInfo();
    info->title = std::filesystem::path(path).stem().string();

    FILE *f = qemu_fopen(path, "rb");
    if (!f) {
        return false;
    }

    uint8_t vd[28];
    bool found = false;
    for (uint64_t base : { (uint64_t)0, kRedumpGameOffset }) {
        if (ReadAt(f, base + kVolumeDescriptor, vd, sizeof(vd)) &&
            memcmp(vd, kMagic, kMagicLen) == 0) {
            info->offset = base;
            found = true;
            break;
        }
    }
    if (!found) {
        fclose(f);
        return false;
    }
    info->valid = true;

    // Everything below is a bonus: a disc with no readable default.xbe
    // (homebrew, odd layouts) still loads, it just has no ID for artwork.
    uint32_t root_sector = Le32(vd + 20), root_size = Le32(vd + 24);
    if (root_size == 0 || root_size > (4 << 20)) {
        fclose(f);
        return true;
    }
    std::vector<uint8_t> dir(root_size);
    uint32_t xbe_sector = 0, xbe_size = 0;
    if (!ReadAt(f, info->offset + (uint64_t)root_sector * kSector, dir.data(),
                dir.size()) ||
        !FindInRoot(dir, "default.xbe", &xbe_sector, &xbe_size)) {
        fclose(f);
        return true;
    }

    uint64_t xbe_off = info->offset + (uint64_t)xbe_sector * kSector;
    uint8_t hdr[0x11c];
    if (xbe_size < sizeof(hdr) || !ReadAt(f, xbe_off, hdr, sizeof(hdr)) ||
        memcmp(hdr, "XBEH", 4) != 0) {
        fclose(f);
        return true;
    }
    uint32_t image_base = Le32(hdr + 0x104);
    uint32_t headers_size = Le32(hdr + 0x108);
    uint32_t cert_addr = Le32(hdr + 0x118);
    uint32_t cert_off = cert_addr - image_base;
    uint8_t cert[12 + 80];
    if (cert_addr < image_base || cert_off + sizeof(cert) > headers_size ||
        cert_off + sizeof(cert) > xbe_size ||
        !ReadAt(f, xbe_off + cert_off, cert, sizeof(cert))) {
        fclose(f);
        return true;
    }
    fclose(f);

    info->title_id = Le32(cert + 8);

    gunichar2 name16[41];
    for (int i = 0; i < 40; i++) {
        name16[i] = Le16(cert + 12 + i * 2);
    }
    name16[40] = 0;
    char *name = g_utf16_to_utf8(name16, -1, nullptr, nullptr, nullptr);
    if (name) {
        g_strstrip(name);
        if (name[0]) {
            info->title = name;
        }
        g_free(name);
    }
    return true;
}
