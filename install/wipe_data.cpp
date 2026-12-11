/*
 * Copyright (C) 2019 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "install/wipe_data.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <android-base/unique_fd.h>
#include <fstab/fstab.h>
#include <fs_mgr/roots.h>
#include <libdm/dm.h>
#include <selinux/android.h>
#include <selinux/label.h>
#include <selinux/selinux.h>

#include "bootloader_message/bootloader_message.h"
#include "install/snapshot_utils.h"
#include "recovery_ui/ui.h"
#include "recovery_utils/logging.h"
#include "recovery_utils/roots.h"

constexpr const char* CACHE_ROOT = "/cache";
constexpr const char* DATA_ROOT = "/data";
constexpr const char* METADATA_ROOT = "/metadata";

// DFE marker. When present, the ROM mounts /data with the unencrypted fstab
// variant (see device init: zeroone_dfe_check). It is only written right after
// /data has been formatted, so the marker and the state of /data always agree.
constexpr const char* DFE_DIR = "/metadata/zeroone";
constexpr const char* DFE_MARKER = "/metadata/zeroone/dfe";

static bool HasMetadata() {
  return volume_for_mount_point(METADATA_ROOT) != nullptr;
}

bool IsDataEncryptionDisabled() {
  if (!HasMetadata() || ensure_path_mounted(METADATA_ROOT) != 0) {
    return false;
  }
  return access(DFE_MARKER, F_OK) == 0;
}

// Creates |path| with the label file_contexts gives it, so it is right even on
// a freshly formatted /metadata whose root is still unlabeled.
static void SetCreateContext(selabel_handle* sehandle, const char* path, mode_t mode) {
  char* context = nullptr;
  if (sehandle != nullptr && selabel_lookup(sehandle, &context, path, mode) == 0) {
    setfscreatecon(context);
    freecon(context);
  }
}

static bool SetDfeMarker(bool disable_encryption) {
  if (!HasMetadata()) {
    LOG(ERROR) << "No /metadata partition; cannot store the encryption choice";
    return false;
  }
  if (ensure_path_mounted(METADATA_ROOT) != 0) {
    LOG(ERROR) << "Failed to mount " << METADATA_ROOT;
    return false;
  }

  if (!disable_encryption) {
    if (unlink(DFE_MARKER) != 0 && errno != ENOENT) {
      PLOG(ERROR) << "Failed to remove " << DFE_MARKER;
      return false;
    }
    sync();
    return true;
  }

  std::unique_ptr<selabel_handle, decltype(&selabel_close)> sehandle(
      selinux_android_file_context_handle(), &selabel_close);

  SetCreateContext(sehandle.get(), DFE_DIR, S_IFDIR);
  int ret = mkdir(DFE_DIR, 0700);
  int saved_errno = errno;
  setfscreatecon(nullptr);
  if (ret != 0 && saved_errno != EEXIST) {
    errno = saved_errno;
    PLOG(ERROR) << "Failed to create " << DFE_DIR;
    return false;
  }

  // Recreate marker fresh so it always carries the exact file_contexts SELinux label.
  (void)unlink(DFE_MARKER);
  SetCreateContext(sehandle.get(), DFE_MARKER, S_IFREG);
  android::base::unique_fd fd(open(DFE_MARKER, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
  saved_errno = errno;
  setfscreatecon(nullptr);
  if (fd == -1) {
    errno = saved_errno;
    PLOG(ERROR) << "Failed to create " << DFE_MARKER;
    return false;
  }
  if (!android::base::WriteStringToFd("1\n", fd) || fsync(fd) != 0) {
    PLOG(ERROR) << "Failed to write " << DFE_MARKER;
    return false;
  }
  sync();
  return true;
}

static bool EraseVolume(const char* volume, RecoveryUI* ui, std::string_view new_fstype) {
  LOG(INFO) << "Erasing volume " << volume << " with new filesystem type " << new_fstype;
  bool is_cache = (strcmp(volume, CACHE_ROOT) == 0);

  std::vector<saved_log_file> log_files;
  if (is_cache) {
    // If we're reformatting /cache, we load any past logs (i.e. "/cache/recovery/last_*") and the
    // current log ("/cache/recovery/log") into memory, so we can restore them after the reformat.
    log_files = ReadLogFilesToMemory();
  }

  ui->Print("Formatting %s...\n", volume);

  Volume* vol = volume_for_mount_point(volume);
  if (vol->fs_mgr_flags.logical) {
    android::dm::DeviceMapper& dm = android::dm::DeviceMapper::Instance();

    map_logical_partitions();
    // map_logical_partitions is non-blocking, so check for some limited time
    // if it succeeded
    for (int i = 0; i < 500; i++) {
      if (vol->blk_device[0] == '/' ||
          dm.GetState(vol->blk_device) == android::dm::DmDeviceState::ACTIVE)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (vol->blk_device[0] != '/' && !dm.GetDmDevicePathByName(vol->blk_device, &vol->blk_device)) {
      PLOG(ERROR) << "Failed to find dm device path for " << vol->blk_device;
      return false;
    }

    int fd = open(vol->blk_device.c_str(), O_RDWR);
    if (fd < 0) {
      PLOG(ERROR) << "Failed to open " << vol->blk_device;
      return false;
    }

    int val = 0;
    if (ioctl(fd, BLKROSET, &val) != 0) {
      PLOG(ERROR) << "Failed to set " << vol->blk_device << " rw";
      close(fd);
      return false;
    }

    close(fd);
  }

  std::string blk_device;

  if (!android::base::Realpath(vol->blk_device, &blk_device)) {
    PLOG(ERROR) << "Failed to convert \"" << vol->blk_device << "\" to absolute path";
    return false;
  }

  if (ensure_volume_unmounted(blk_device) == -1) {
    PLOG(ERROR) << "Failed to unmount volume!";
    return false;
  }

  int result = format_volume(volume, "", new_fstype);

  if (is_cache) {
    RestoreLogFilesAfterFormat(log_files);
  }

  return (result == 0);
}

bool WipeCache(RecoveryUI* ui, const std::function<bool()>& confirm_func,
               std::string_view new_fstype) {
  bool has_cache = volume_for_mount_point("/cache") != nullptr;
  if (!has_cache) {
    ui->Print("No /cache partition found.\n");
    return false;
  }

  if (confirm_func && !confirm_func()) {
    return false;
  }

  ui->Print("\n-- Wiping cache...\n");
  ui->SetBackground(RecoveryUI::ERASING);
  ui->SetProgressType(RecoveryUI::INDETERMINATE);

  bool success = EraseVolume("/cache", ui, new_fstype);
  ui->Print("Cache wipe %s.\n", success ? "complete" : "failed");
  return success;
}

// |disable_encryption|: the encryption mode /data gets after the wipe. Without
// a value the current mode is kept, so a plain factory reset does not silently
// re-enable encryption on a DFE device.
static bool WipeDataImpl(Device* device, bool keep_memtag_mode, std::string_view data_fstype,
                         std::optional<bool> disable_encryption) {
  RecoveryUI* ui = device->GetUI();
  const bool dfe = disable_encryption.value_or(IsDataEncryptionDisabled());
  ui->Print("\n-- Wiping data %.*s...\n", static_cast<int>(data_fstype.size()), data_fstype.data());
  ui->SetBackground(RecoveryUI::ERASING);
  ui->SetProgressType(RecoveryUI::INDETERMINATE);

  if (!FinishPendingSnapshotMerges(device)) {
    ui->Print("Unable to check update status or complete merge, cannot wipe partitions.\n");
    return false;
  }

  bool success = device->PreWipeData();
  if (success) {
    success &= EraseVolume(DATA_ROOT, ui, data_fstype);
    bool has_cache = volume_for_mount_point("/cache") != nullptr;
    if (has_cache) {
      success &= EraseVolume(CACHE_ROOT, ui, data_fstype);
    }
    if (volume_for_mount_point(METADATA_ROOT) != nullptr) {
      success &= EraseVolume(METADATA_ROOT, ui, data_fstype);
    }
  }
  if (keep_memtag_mode) {
    ui->Print("NOT resetting memtag message as per request...\n");
  } else {
    ui->Print("Resetting memtag message...\n");
    std::string err;
    if (!WriteMiscMemtagMessage({}, &err)) {
      ui->Print("Failed to reset memtag message: %s\n", err.c_str());
      success = false;
    }
  }
  if (success && dfe) {
    // WipeData formatted /metadata, so only the disabled state needs writing.
    if (SetDfeMarker(true)) {
      ui->Print("Encryption disabled: /data will be formatted unencrypted on next boot.\n");
    } else {
      ui->Print("Failed to store the encryption choice; /data stays encrypted.\n");
      success = false;
    }
  } else if (success && HasMetadata()) {
    success &= SetDfeMarker(false);
  }
  if (success) {
    success &= device->PostWipeData();
  }
  ui->Print("Data wipe %s.\n", success ? "complete" : "failed");
  return success;
}

bool WipeData(Device* device, bool keep_memtag_mode, std::string_view data_fstype) {
  return WipeDataImpl(device, keep_memtag_mode, data_fstype, std::nullopt);
}

bool WipeDataSetEncryption(Device* device, bool disable_encryption) {
  return WipeDataImpl(device, false, "", disable_encryption);
}

static bool IsMountPointMounted(const char* mount_point) {
  android::fs_mgr::Fstab mounted;
  if (!android::fs_mgr::ReadFstabFromFile("/proc/mounts", &mounted)) {
    return false;
  }
  for (const auto& entry : mounted) {
    if (entry.mount_point == mount_point) {
      return true;
    }
  }
  return false;
}

// Checks whether the raw userdata block device starts with a plaintext F2FS or
// EXT4 superblock. Metadata-encrypted /data (dm-default-key) reads as ciphertext
// and fails this check immediately without attempting a mount.
static bool HasPlaintextDataSuperblock(const std::string& blk_device, std::string* fs_detected,
                                       std::string* err) {
  std::string real_path;
  if (!android::base::Realpath(blk_device, &real_path)) {
    real_path = blk_device;
  }
  android::base::unique_fd fd(open(real_path.c_str(), O_RDONLY | O_CLOEXEC));
  if (fd == -1) {
    *err = android::base::StringPrintf("cannot open %s (%s)", real_path.c_str(), strerror(errno));
    return false;
  }

  unsigned char buf[8192] = {};
  ssize_t n = pread(fd.get(), buf, sizeof(buf), 0);
  if (n < 5124) {
    *err = "short read from userdata superblock";
    return false;
  }

  auto read_le32 = [&](size_t off) -> uint32_t {
    return static_cast<uint32_t>(buf[off]) | (static_cast<uint32_t>(buf[off + 1]) << 8) |
           (static_cast<uint32_t>(buf[off + 2]) << 16) |
           (static_cast<uint32_t>(buf[off + 3]) << 24);
  };
  auto read_le16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>(buf[off]) | (static_cast<uint16_t>(buf[off + 1]) << 8);
  };

  constexpr uint32_t kF2fsSuperMagic = 0xF2F52010u;
  constexpr uint16_t kExt4SuperMagic = 0xEF53u;

  if (read_le32(1024) == kF2fsSuperMagic || read_le32(5120) == kF2fsSuperMagic) {
    *fs_detected = "f2fs";
    return true;
  }
  if (read_le16(1024 + 56) == kExt4SuperMagic) {
    *fs_detected = "ext4";
    return true;
  }

  *err = "no plaintext f2fs/ext4 superblock found (userdata is metadata-encrypted)";
  return false;
}

bool MigrateLegacyDfe(Device* device) {
  RecoveryUI* ui = device->GetUI();
  ui->Print("\n-- Migrating legacy DFE (keep data)...\n");

  if (!HasMetadata() || ensure_path_mounted(METADATA_ROOT) != 0) {
    ui->Print("Error: /metadata partition is unavailable.\n");
    return false;
  }

  // Layer 1: Reject if metadata encryption keys exist in /metadata/vold.
  if (access("/metadata/vold/metadata_encryption/key/encrypted_key", F_OK) == 0 ||
      access("/metadata/vold/metadata_encryption/key/keymaster_key_blob", F_OK) == 0 ||
      access("/metadata/vold/metadata_encryption/key/version", F_OK) == 0) {
    ui->Print("Refused: active metadata encryption keys found in /metadata.\n");
    ui->Print("Your /data is encrypted. No changes were made.\n");
    ui->Print("Use 'Format data & change encryption' instead.\n");
    return false;
  }

  // Layer 2: Verify userdata has a plaintext F2FS/EXT4 superblock.
  Volume* data_vol = volume_for_mount_point(DATA_ROOT);
  if (data_vol == nullptr) {
    ui->Print("Error: /data volume not found in recovery fstab.\n");
    return false;
  }

  std::string fs_detected;
  std::string probe_err;
  if (!HasPlaintextDataSuperblock(data_vol->blk_device, &fs_detected, &probe_err)) {
    ui->Print("Refused: %s.\n", probe_err.c_str());
    ui->Print("Your /data appears encrypted. No changes were made.\n");
    ui->Print("Use 'Format data & change encryption' instead.\n");
    return false;
  }
  ui->Print("Detected plaintext %s filesystem on /data.\n", fs_detected.c_str());

  // Layer 3: Mount /data and ensure FBE (/data/unencrypted) is not active.
  const bool was_mounted = IsMountPointMounted(DATA_ROOT);
  if (!was_mounted && ensure_path_mounted(DATA_ROOT) != 0) {
    ui->Print("Refused: could not mount /data as plaintext.\n");
    ui->Print("No changes were made.\n");
    return false;
  }

  const bool has_fbe = (access("/data/unencrypted/key", F_OK) == 0 ||
                        access("/data/unencrypted/mode", F_OK) == 0);
  if (!was_mounted) {
    ensure_path_unmounted(DATA_ROOT);
  }

  if (has_fbe) {
    ui->Print("Refused: File-Based Encryption (/data/unencrypted) is active.\n");
    ui->Print("Your /data is encrypted. No changes were made.\n");
    ui->Print("Use 'Format data & change encryption' instead.\n");
    return false;
  }

  if (!SetDfeMarker(true)) {
    ui->Print("Error: failed to write /metadata/zeroone/dfe.\n");
    return false;
  }

  ui->Print("Migration complete: ZeroOne DFE marker enabled.\n");
  ui->Print("Your data was kept. Future ZeroOne OTAs will preserve DFE.\n");
  return true;
}

bool WipeSystem(RecoveryUI* ui, const std::function<bool()>& confirm_func,
                std::string_view new_fstype) {
  if (confirm_func && !confirm_func()) {
    return false;
  }

  ui->Print("\n-- Wiping system...\n");
  bool success = EraseVolume(android::fs_mgr::GetSystemRoot().c_str(), ui, new_fstype);
  ui->Print("System wipe %s.\n", success ? "complete" : "failed");
  return success;
}
