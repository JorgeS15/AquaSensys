#include "zip.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unistd.h>
#include "esp_rom_crc.h"
#include "miniz.h"
#include "storage.hpp"

namespace {

struct Entry { std::string name, path; uint16_t method; uint32_t crc, packed, size, header; };
struct Close { void operator()(FILE *f) const { if (f) fclose(f); } };
using File = std::unique_ptr<FILE, Close>;

uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t u32(const uint8_t *p) { return u16(p) | ((uint32_t)u16(p + 2) << 16); }

constexpr uint32_t kMaxFile = 2 * 1024 * 1024;
constexpr size_t kIn = 1024;

std::string read_directory(FILE *f, std::vector<Entry> &out)
{
    // The end record is the last 22 bytes, or a little before with a comment
    fseek(f, 0, SEEK_END);
    const long size = ftell(f), tail = std::min(size, 1024L);
    std::vector<uint8_t> b(tail);
    fseek(f, size - tail, SEEK_SET);
    if ((long)fread(b.data(), 1, tail, f) != tail) return "the file can't be read";
    long end = tail - 22;
    while (end >= 0 && u32(&b[end]) != 0x06054b50) end--;
    if (end < 0) return "not a zip file";
    const int count = u16(&b[end + 10]);
    fseek(f, (long)u32(&b[end + 16]), SEEK_SET);

    for (int i = 0; i < count; i++) {
        uint8_t h[46];
        if (fread(h, 1, sizeof h, f) != sizeof h || u32(h) != 0x02014b50) return "the zip file is damaged";
        const uint16_t name_len = u16(h + 28);
        if (name_len > 200) return "a name in the zip file is too long";
        std::string name(name_len, '\0');
        if (fread(name.data(), 1, name_len, f) != name_len) return "the zip file is damaged";
        fseek(f, u16(h + 30) + u16(h + 32), SEEK_CUR);

        if (name.empty() || name.back() == '/') continue;           // a folder
        const auto slash = name.rfind('/');                         // everything goes to the root
        if (slash != std::string::npos) name = name.substr(slash + 1);
        if (name == "config.json") continue;                        // never over the unit's settings
        Entry e;
        e.name = name;
        if (!storage_path(name, e.path)) return "the zip file has a name that can't be used: " + name;
        e.method = u16(h + 10);
        e.crc = u32(h + 16);
        e.packed = u32(h + 20);
        e.size = u32(h + 24);
        e.header = u32(h + 42);
        if (e.method != 0 && e.method != 8) return name + ": unsupported compression";
        if ((u16(h + 8) & 1) || e.size > kMaxFile || e.packed > kMaxFile) return name + ": encrypted or too large";
        out.push_back(e);
    }
    return out.empty() ? "the zip file is empty" : "";
}

struct Work {
    tinfl_decompressor inflator;
    uint8_t in[kIn];
    uint8_t dict[TINFL_LZ_DICT_SIZE];
};

std::string unpack(FILE *f, const Entry &e, Work &w)
{
    uint8_t h[30];
    fseek(f, (long)e.header, SEEK_SET);
    if (fread(h, 1, sizeof h, f) != sizeof h || u32(h) != 0x04034b50) return "the zip file is damaged";
    fseek(f, u16(h + 26) + u16(h + 28), SEEK_CUR);

    File out(fopen((e.path + ".part").c_str(), "wb"));
    if (!out) return "can't write to the microSD card";
    uint32_t left = e.packed, written = 0, crc = 0;
    auto put = [&](const uint8_t *d, size_t n) {
        crc = esp_rom_crc32_le(crc, d, n);
        written += n;
        return written <= e.size && fwrite(d, 1, n, out.get()) == n;
    };

    if (e.method == 0) {
        while (left) {
            const size_t n = std::min<uint32_t>(left, kIn);
            if (fread(w.in, 1, n, f) != n) return "the zip file is cut short";
            if (!put(w.in, n)) return "writing to the microSD card failed";
            left -= n;
        }
    } else {
        tinfl_init(&w.inflator);
        size_t have = 0, at = 0, dict_at = 0;
        for (;;) {
            if (!have && left) {
                have = std::min<uint32_t>(left, kIn);
                if (fread(w.in, 1, have, f) != have) return "the zip file is cut short";
                left -= have;
                at = 0;
            }
            size_t in_n = have, out_n = TINFL_LZ_DICT_SIZE - dict_at;
            const tinfl_status st = tinfl_decompress(&w.inflator, w.in + at, &in_n, w.dict, w.dict + dict_at, &out_n,
                                                     left ? TINFL_FLAG_HAS_MORE_INPUT : 0);
            have -= in_n;
            at += in_n;
            if (out_n && !put(w.dict + dict_at, out_n)) return e.name + ": damaged, or the card is full";
            dict_at = (dict_at + out_n) & (TINFL_LZ_DICT_SIZE - 1);
            if (st == TINFL_STATUS_DONE) break;
            if (st < TINFL_STATUS_DONE || (!in_n && !out_n && !left)) return e.name + " is damaged";
        }
    }
    if (fflush(out.get()) != 0) return "writing to the microSD card failed";
    fsync(fileno(out.get()));
    return written == e.size && crc == e.crc ? "" : e.name + " is damaged";
}

} // namespace

std::string zip_install(const std::string &zip_path, std::vector<std::string> &files)
{
    File f(fopen(zip_path.c_str(), "rb"));
    if (!f) return "the zip file can't be opened";
    std::vector<Entry> entries;
    std::string err = read_directory(f.get(), entries);
    if (!err.empty()) return err;
    std::unique_ptr<Work> w(new (std::nothrow) Work);
    if (!w) return "not enough memory; try again after a restart";

    // Everything unpacked and checked first, then put in place
    size_t done = 0;
    for (; done < entries.size() && err.empty(); done++) err = unpack(f.get(), entries[done], *w);
    if (!err.empty()) {
        for (size_t i = 0; i < done; i++) unlink((entries[i].path + ".part").c_str());
        return err;
    }
    for (const Entry &e : entries) {
        if (!storage_replace(e.path + ".part", e.path)) return "could not replace " + e.name;
        files.push_back(e.name);
    }
    return "";
}
