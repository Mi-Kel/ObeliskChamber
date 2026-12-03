// SPDX-License-Identifier: GPL-3.0-or-later
// A RomFS image synthesised from a host folder: the byte-addressed storage nn::fs::MountRom reads (fsp-srv OpenDataStorageByCurrentProcess
// returns it as an IStorage; the SDK parses the RomFS tables itself). Nothing is copied: the metadata tables are built in memory and
// file data is read from the host files on demand.
//
// Image layout (https://switchbrew.org/wiki/RomFS, libnx romfs_dev / yuzu fsmitm_romfsbuild): the 0x50-byte header at offset 0 (padded
// to 0x200), the file data partition from 0x200 (each file starts at a multiple of 0x10 from the partition start, in the order of the
// file table), then the directory hash table, directory table, file hash table and file table, each 4-byte aligned; the header holds
// the offsets and sizes. Entries are sorted by name (byte order) within a directory.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nxrt::services::fs {

// Edits of files while the image is laid out (code mods, nxrt/mod_api.h edit_file). A file whose path `wants` accepts is read whole and
// handed to `edit`; when that returns true the image serves the changed bytes from memory, with their new size. Paths are image
// paths ("/GameData/Job.bin"). Files over max_size are left alone.
struct RomfsEdits {
    std::function<bool(const std::string& path)> wants;
    std::function<bool(const std::string& path, std::vector<uint8_t>& data)> edit;
    uint64_t max_size = 256ull << 20;
};

// [fs] prescan (C1, start-up): reads the trees of these host folders (the game's RomFS folder, the RomFS mods' folders) on a background
// thread, so the first build() that names one of them takes the tree read there instead of reading the folder again. The game opens its
// RomFS a second or two after the start, after the window and the Vulkan device are made; the read overlaps with that. A folder build()
// asks for while it is still being read is waited for; one it never asks for is dropped, read or not; a start-up read that failed is read
// again by build(). Each tree is taken once (a later build reads the folder again). Folders that are not there, and .nup packages, are
// left out. Call once; later calls are ignored.
void romfs_prescan(const std::vector<std::string>& folders);
// Folders romfs_prescan read that build() has taken (tests).
uint32_t romfs_prescan_taken();

// [fs] romfs_cache (off by default): the tree of the game's own RomFS folder `base_host_dir` is kept in the file `cache_file` and read
// from it at the next start instead of walking the folder again, when the folder's path, its modification time and its direct children
// (names, sizes, times) still match. Mods' folders are always read fresh, so mod layering is unchanged. A failed read of any RomFS file
// later deletes the cache so the next start reads the folder again. Port of fefw-recomp's [fs] romfs_cache (metrist38/fefw-recomp,
// GPL-3.0, PRs #156 and #158). Call before romfs_prescan and build(); an empty cache_file turns it off.
void romfs_cache_set(const std::string& base_host_dir, const std::string& cache_file);

class RomfsImage {
public:
    RomfsImage();
    ~RomfsImage();
    // Scans `host_dir` (recursively; names are taken as UTF-8 from the host paths) and builds the tables. `host_dir` may also name a .nup
    // package (nxrt/nup.h): its RomFS is served from the package file. False with *err set when the
    // folder does not exist or an entry cannot be described. Replaces an earlier build.
    // `overlays` are host folders laid over the tree in order (RomFS mods, LayeredFS style; a later one wins): a file at the same path
    // replaces the game's, a new path is added. Names match the game's ignoring ASCII case and keep the game's spelling. An overlay that
    // cannot be read is skipped with a warning; it never fails the build.
    // `edits` (optional) is applied to the merged tree, so an edit sees a mod's replacement of a file, not the game's original.
    bool build(const std::string& host_dir, std::string* err = nullptr, const std::vector<std::string>& overlays = {},
               const RomfsEdits* edits = nullptr);
    bool built() const;
    uint64_t size() const;                                  // total image size in bytes
    // Copies [offset, offset + len) of the image into dst. False when the range is outside the image or a host file cannot be read
    // (a file that shrank since build() reads as an error, not as zeros). Thread safe; any number of readers may call it at once.
    bool read(uint64_t offset, void* dst, uint64_t len) const;
    struct Stats {
        uint32_t files = 0, dirs = 0;                       // dirs counts the root
        uint64_t data_bytes = 0;                            // sum of file sizes
        uint64_t data_offset = 0;                           // header.file_partition_ofs
        uint32_t overlay_files = 0;                         // files served from overlays (replaced or added)
        uint32_t edited_files = 0;                          // files served from memory after an edit (RomfsEdits)
    };
    Stats stats() const;
    // Image offset and size of a file by its path inside the image ("/a/b.bin", case sensitive), for tests and logs. False when absent.
    bool file_extent(const std::string& path, uint64_t* offset, uint64_t* size) const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace nxrt::services::fs
