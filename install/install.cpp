/*
 * Copyright (C) 2007 The Android Open Source Project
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

#include "install/install.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parsedouble.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>

#include "bootloader_message/bootloader_message.h"
#include "install/snapshot_utils.h"
#include "install/spl_check.h"
#include "install/wipe_data.h"
#include "install/wipe_device.h"
#include "otautil/error_code.h"
#include "otautil/package.h"
#include "otautil/paths.h"
#include "otautil/sysutil.h"
#include "otautil/verifier.h"
#include "private/setup_commands.h"
#include "recovery_ui/device.h"
#include "recovery_ui/ui.h"
#include "recovery_utils/roots.h"
#include "recovery_utils/thermalutil.h"

using namespace std::chrono_literals;

bool ask_to_ab_reboot(Device* device);
bool ask_to_cancel_ota(Device* device);
bool ask_to_continue_unverified(Device* device);
bool ask_to_continue_downgrade(Device* device);
bool ask_to_continue_spl_downgrade(Device* device);

static constexpr int kRecoveryApiVersion = 3;
// We define RECOVERY_API_VERSION in Android.mk, which will be picked up by build system and packed
// into target_files.zip. Assert the version defined in code and in Android.mk are consistent.
static_assert(kRecoveryApiVersion == RECOVERY_API_VERSION, "Mismatching recovery API versions.");

// The charater used to separate dynamic fingerprints. e.x. sargo|aosp-sargo
#define FINGERPRING_SEPARATOR "|"
static constexpr auto&& RELEASE_KEYS_TAG = "release-keys";
// If brick packages are smaller than |MEMORY_PACKAGE_LIMIT|, read the entire package into memory
static constexpr size_t MEMORY_PACKAGE_LIMIT = 1024 * 1024;

static std::condition_variable finish_log_temperature;

// Why the running install failed, shown when it ends. The first, most specific reason wins.
static std::string g_failure_reason;
static std::string g_failure_hint;

static void SetFailure(const std::string& reason, const std::string& hint) {
  if (g_failure_reason.empty()) {
    g_failure_reason = reason;
    g_failure_hint = hint;
  }
}

static constexpr const char* kRedownloadHint =
    "Download the package again (compare its size or checksum with the release) and flash the "
    "new copy.";
static constexpr const char* kRetryHint =
    "Advanced > Reboot to recovery, then flash again. If it fails again, download the package "
    "again.";

void ReportInstallFailure(RecoveryUI* ui, const std::string& reason, const std::string& hint) {
  ui->Print("\nInstall failed: %s\n", reason.c_str());
  if (!hint.empty()) {
    ui->Print("What to do: %s\n", hint.c_str());
  }
  ui->SetInstallStatus(RecoveryUI::InstallState::FAILED, reason);
}

std::string DescribeUpdateEngineError(int code, std::string* hint) {
  std::string unused;
  if (hint == nullptr) hint = &unused;
  switch (code) {
    case 9:  // kDownloadTransferError
      *hint = "For adb sideload, keep the cable connected and the PC awake, try another cable or "
              "port, and sideload again. For a file on storage, copy it again.";
      return "Reading the package stopped part way.";
    case 10:  // kPayloadHashMismatchError
    case 11:  // kPayloadSizeMismatchError
    case 13:  // kDownloadNewPartitionInfoError
    case 21:  // kDownloadInvalidMetadataMagicString
    case 23:  // kDownloadManifestParseError
    case 27:  // kDownloadOperationHashVerificationError
    case 28:  // kDownloadOperationExecutionError
    case 29:  // kDownloadOperationHashMismatch
    case 32:  // kDownloadInvalidMetadataSize
    case 38:  // kDownloadOperationHashMissingError
      *hint = kRedownloadHint;
      return "The package is damaged or incomplete: its data does not match its checksums.";
    case 12:  // kDownloadPayloadVerificationError
    case 17:  // kSignedDeltaPayloadExpectedError
    case 18:  // kDownloadPayloadPubKeyVerificationError
    case 22:  // kDownloadSignatureMissingInManifest
    case 24:  // kDownloadMetadataSignatureError
    case 25:  // kDownloadMetadataSignatureVerificationError
    case 26:  // kDownloadMetadataSignatureMismatch
    case 33:  // kDownloadInvalidMetadataSignature
    case 39:  // kDownloadMetadataSignatureMissingError
      *hint = "Flash a package signed with the same key as this recovery (an official build with "
              "the official recovery), or flash the recovery that came with this build first.";
      return "The package is signed with a different key than this recovery accepts.";
    case 6:  // kPayloadMismatchedType
      *hint = "Use the full package instead of the incremental one.";
      return "This incremental package does not match the installed build.";
    case 44:  // kUnsupportedMajorPayloadVersion
    case 45:  // kUnsupportedMinorPayloadVersion
      *hint = "Update the recovery to the one from the same build, then flash again.";
      return "The package was made for a newer recovery.";
    case 51:  // kPayloadTimestampError
      *hint = "Downgrading needs a clean start: Factory reset > Format data, then flash the "
              "older build.";
      return "The package is older than the installed build (downgrade).";
    case 4:   // kFilesystemCopierError
    case 7:   // kInstallDeviceOpenError
    case 8:   // kKernelDeviceOpenError
    case 14:  // kDownloadWriteError
    case 15:  // kNewRootfsVerificationError
    case 16:  // kNewKernelVerificationError
    case 20:  // kDownloadStateInitializationError
    case 47:  // kFilesystemVerifierError
    case 56:  // kVerityCalculationError
      *hint = kRetryHint;
      return "Writing or checking the partitions of the other slot failed.";
    case 60:  // kNotEnoughSpace
      // In recovery update_engine already falls back from snapshots to writing the partitions
      // directly, replacing the current slot's if needed; this means even that does not fit.
      *hint = "Use a build made for this device.";
      return "The new build does not fit in the super partition.";
    case 5:   // kPostinstallRunnerError
    case 63:  // kPostInstallMountError
      *hint = kRetryHint;
      return "The new build's post-install step failed.";
    case 52:  // kUpdatedButNotActive
      *hint = "Use Advanced > Switch slot, then reboot.";
      return "The build was written but its slot could not be made active.";
    case 61:  // kDeviceCorrupted
      *hint = "Flash the full package again; if it repeats, flash the firmware and the build "
              "with fastboot.";
      return "A partition failed verification (the device reports corruption).";
    case 64:  // kOverlayfsenabledError
      *hint = "Boot the system, run 'adb enable-verity', reboot, then flash again.";
      return "Overlayfs from 'adb remount' is still active.";
    case 65:  // kUpdateProcessing
      *hint = kRetryHint;
      return "Another update is still being processed.";
    case 66:  // kUpdateAlreadyInstalled
      *hint = "Reboot to start it.";
      return "This build is already installed in the other slot.";
    case 48:  // kUserCanceled
      *hint = "Flash again.";
      return "The install was cancelled.";
    default:
      *hint = kRetryHint;
      return android::base::StringPrintf("The installer reported an unexpected error (code %d).",
                                         code);
  }
}
static bool isInStringList(const std::string& target_token, const std::string& str_list,
                           const std::string& deliminator);

bool ReadMetadataFromPackage(ZipArchiveHandle zip, std::map<std::string, std::string>* metadata) {
  CHECK(metadata != nullptr);

  static constexpr const char* METADATA_PATH = "META-INF/com/android/metadata";
  ZipEntry64 entry;
  if (FindEntry(zip, METADATA_PATH, &entry) != 0) {
    return false;
  }

  uint32_t length = entry.uncompressed_length;
  std::string metadata_string(length, '\0');
  int32_t err =
      ExtractToMemory(zip, &entry, reinterpret_cast<uint8_t*>(&metadata_string[0]), length);
  if (err != 0) {
    LOG(ERROR) << "Failed to extract " << METADATA_PATH << ": " << ErrorCodeString(err);
    return false;
  }

  for (const std::string& line : android::base::Split(metadata_string, "\n")) {
    size_t eq = line.find('=');
    if (eq != std::string::npos) {
      metadata->emplace(android::base::Trim(line.substr(0, eq)),
                        android::base::Trim(line.substr(eq + 1)));
    }
  }

  return true;
}

// Gets the value for the given key in |metadata|. Returns an emtpy string if the key isn't
// present.
static std::string get_value(const std::map<std::string, std::string>& metadata,
                             const std::string& key) {
  const auto& it = metadata.find(key);
  return (it == metadata.end()) ? "" : it->second;
}

static std::string OtaTypeToString(OtaType type) {
  switch (type) {
    case OtaType::AB:
      return "AB";
    case OtaType::BLOCK:
      return "BLOCK";
    case OtaType::BRICK:
      return "BRICK";
  }
}

// Read the build.version.incremental of src/tgt from the metadata and log it to last_install.
static void ReadSourceTargetBuild(const std::map<std::string, std::string>& metadata,
                                  std::vector<std::string>* log_buffer) {
  // Examples of the pre-build and post-build strings in metadata:
  //   pre-build-incremental=2943039
  //   post-build-incremental=2951741
  auto source_build = get_value(metadata, "pre-build-incremental");
  if (!source_build.empty()) {
    log_buffer->push_back("source_build: " + source_build);
  }

  auto target_build = get_value(metadata, "post-build-incremental");
  if (!target_build.empty()) {
    log_buffer->push_back("target_build: " + target_build);
  }
}

// Checks the build version, fingerprint and timestamp in the metadata of the A/B package.
// Downgrading is not allowed unless explicitly enabled in the package and only for
// incremental packages.
static bool CheckAbSpecificMetadata(const std::map<std::string, std::string>& metadata,
                                    RecoveryUI* ui, bool spl_downgrade_approved) {
  // Incremental updates should match the current build.
  auto device_pre_build = android::base::GetProperty("ro.build.version.incremental", "");
  auto pkg_pre_build = get_value(metadata, "pre-build-incremental");
  if (!pkg_pre_build.empty() && pkg_pre_build != device_pre_build) {
    LOG(ERROR) << "Package is for source build " << pkg_pre_build << " but expected "
               << device_pre_build;
    SetFailure("This incremental package needs build " + pkg_pre_build + ", but build " +
                   device_pre_build + " is installed.",
               "Use the full package instead of the incremental one.");
    return false;
  }

  auto device_fingerprint = android::base::GetProperty("ro.build.fingerprint", "");
  auto pkg_pre_build_fingerprint = get_value(metadata, "pre-build");
  if (!pkg_pre_build_fingerprint.empty() &&
      !isInStringList(device_fingerprint, pkg_pre_build_fingerprint, FINGERPRING_SEPARATOR)) {
    LOG(ERROR) << "Package is for source build " << pkg_pre_build_fingerprint << " but expected "
               << device_fingerprint;
    SetFailure("This incremental package was made for another installed build (" +
                   pkg_pre_build_fingerprint + ").",
               "Use the full package instead of the incremental one.");
    return false;
  }

  // Check for downgrade version.
  bool undeclared_downgrade = false;
  int64_t build_timestamp =
      android::base::GetIntProperty("ro.build.date.utc", std::numeric_limits<int64_t>::max());
  int64_t pkg_post_timestamp = 0;
  // We allow to full update to the same version we are running, in case there
  // is a problem with the current copy of that version.
  auto pkg_post_timestamp_string = get_value(metadata, "post-timestamp");
  if (pkg_post_timestamp_string.empty() ||
      !android::base::ParseInt(pkg_post_timestamp_string, &pkg_post_timestamp) ||
      pkg_post_timestamp < build_timestamp) {
    if (get_value(metadata, "ota-downgrade") != "yes") {
      LOG(WARNING) << "Update package is older than the current build, expected a build "
                    "newer than timestamp "
                 << build_timestamp << " but package has timestamp " << pkg_post_timestamp
                 << " this is considered a downgrade";
      undeclared_downgrade = true;
    } else if (pkg_pre_build_fingerprint.empty()) {
      LOG(ERROR) << "Downgrade package must have a pre-build version set, not allowed.";
      undeclared_downgrade = true;
    }
  }

  if (!spl_downgrade_approved && undeclared_downgrade &&
      !(ui->IsTextVisible() && ask_to_continue_downgrade(ui->GetDevice()))) {
    SetFailure("The package is older than the installed build (downgrade), and the downgrade "
               "was not confirmed.",
               "To downgrade, use Factory reset > Format data first, flash again and confirm "
               "the downgrade when asked.");
    return false;
  }

  return true;
}

bool CheckPackageMetadata(const std::map<std::string, std::string>& metadata, OtaType ota_type,
                          RecoveryUI* ui, bool spl_downgrade_approved) {
  auto package_ota_type = get_value(metadata, "ota-type");
  auto expected_ota_type = OtaTypeToString(ota_type);
  if (ota_type != OtaType::AB && ota_type != OtaType::BRICK) {
    LOG(INFO) << "Skip package metadata check for ota type " << expected_ota_type;
    return true;
  }

  if (package_ota_type != expected_ota_type) {
    LOG(ERROR) << "Unexpected ota package type, expects " << expected_ota_type << ", actual "
               << package_ota_type;
    SetFailure("This is not a " + expected_ota_type + " OTA package (its type is '" +
                   (package_ota_type.empty() ? "unknown" : package_ota_type) + "').",
               "Use the full package made for this device.");
    return false;
  }

  auto device = android::base::GetProperty("ro.product.device", "");
  auto pkg_device = get_value(metadata, "pre-device");
  // device name can be a | separated list, so need to check
  if (pkg_device.empty() || !isInStringList(device, pkg_device, FINGERPRING_SEPARATOR ":" ",")) {
    LOG(ERROR) << "Package is for product " << pkg_device << " but expected " << device;
    SetFailure("This package is for '" + (pkg_device.empty() ? "an unknown device" : pkg_device) +
                   "', but this device is '" + device + "'.",
               "Download the build made for " + device + ".");
    return false;
  }

  // We allow the package to not have any serialno; and we also allow it to carry multiple serial
  // numbers split by "|"; e.g. serialno=serialno1|serialno2|serialno3 ... We will fail the
  // verification if the device's serialno doesn't match any of these carried numbers.

  auto pkg_serial_no = get_value(metadata, "serialno");
  if (!pkg_serial_no.empty()) {
    auto device_serial_no = android::base::GetProperty("ro.serialno", "");
    bool serial_number_match = false;
    for (const auto& number : android::base::Split(pkg_serial_no, "|")) {
      if (device_serial_no == android::base::Trim(number)) {
        serial_number_match = true;
      }
    }
    if (!serial_number_match) {
      LOG(ERROR) << "Package is for serial " << pkg_serial_no;
      SetFailure("This package is locked to another device's serial number.",
                 "Use a package that is not tied to a serial number.");
      return false;
    }
  } else if (ota_type == OtaType::BRICK) {
    const auto device_build_tag = android::base::GetProperty("ro.build.tags", "");
    if (device_build_tag.empty()) {
      LOG(ERROR) << "Unable to determine device build tags, serial number is missing from package. "
                    "Rejecting the brick OTA package.";
      return false;
    }
    if (device_build_tag == RELEASE_KEYS_TAG) {
      LOG(ERROR) << "Device is release key build, serial number is missing from package. "
                    "Rejecting the brick OTA package.";
      return false;
    }
    LOG(INFO)
        << "Serial number is missing from brick OTA package, permitting anyway because device is "
        << device_build_tag;
  }

  if (ota_type == OtaType::AB) {
    return CheckAbSpecificMetadata(metadata, ui, spl_downgrade_approved);
  }

  return true;
}

static std::string ExtractPayloadProperties(ZipArchiveHandle zip) {
  // For A/B updates we extract the payload properties to a buffer and obtain the RAW payload offset
  // in the zip file.
  static constexpr const char* AB_OTA_PAYLOAD_PROPERTIES = "payload_properties.txt";
  ZipEntry64 properties_entry;
  if (FindEntry(zip, AB_OTA_PAYLOAD_PROPERTIES, &properties_entry) != 0) {
    return {};
  }
  auto properties_entry_length = properties_entry.uncompressed_length;
  if (properties_entry_length > std::numeric_limits<size_t>::max()) {
    LOG(ERROR) << "Failed to extract " << AB_OTA_PAYLOAD_PROPERTIES
               << " because's uncompressed size exceeds size of address space. "
               << properties_entry_length;
    return {};
  }
  std::string payload_properties(properties_entry_length, '\0');
  int32_t err =
      ExtractToMemory(zip, &properties_entry, reinterpret_cast<uint8_t*>(payload_properties.data()),
                      properties_entry_length);
  if (err != 0) {
    LOG(ERROR) << "Failed to extract " << AB_OTA_PAYLOAD_PROPERTIES << ": " << ErrorCodeString(err);
    return {};
  }
  return payload_properties;
}

bool SetUpAbUpdateCommands(const std::string& package, ZipArchiveHandle zip, int status_fd,
                           std::vector<std::string>* cmd) {
  CHECK(cmd != nullptr);

  // For A/B updates we extract the payload properties to a buffer and obtain the RAW payload offset
  // in the zip file.
  const auto payload_properties = ExtractPayloadProperties(zip);
  if (payload_properties.empty()) {
    SetFailure("The package is incomplete: payload_properties.txt is missing or unreadable.",
               kRedownloadHint);
    return false;
  }

  static constexpr const char* AB_OTA_PAYLOAD = "payload.bin";
  ZipEntry64 payload_entry;
  if (FindEntry(zip, AB_OTA_PAYLOAD, &payload_entry) != 0) {
    LOG(ERROR) << "Failed to find " << AB_OTA_PAYLOAD;
    SetFailure("The package is incomplete: payload.bin is missing.", kRedownloadHint);
    return false;
  }
  long payload_offset = payload_entry.offset;
  *cmd = {
    "/system/bin/update_engine_sideload",
    "--payload=file://" + package,
    android::base::StringPrintf("--offset=%ld", payload_offset),
    "--headers=" + std::string(payload_properties.begin(), payload_properties.end()),
    android::base::StringPrintf("--status_fd=%d", status_fd),
  };
  return true;
}

bool SetUpNonAbUpdateCommands(const std::string& package, ZipArchiveHandle zip, int retry_count,
                              int status_fd, std::vector<std::string>* cmd) {
  CHECK(cmd != nullptr);

  // In non-A/B updates we extract the update binary from the package.
  static constexpr const char* UPDATE_BINARY_NAME = "META-INF/com/google/android/update-binary";
  ZipEntry64 binary_entry;
  if (FindEntry(zip, UPDATE_BINARY_NAME, &binary_entry) != 0) {
    LOG(ERROR) << "Failed to find update binary " << UPDATE_BINARY_NAME;
    SetFailure("This zip has no installer (META-INF/com/google/android/update-binary), so it "
               "is not a flashable zip.",
               "Check that you picked the right file; a ROM, GApps or Magisk zip has one.");
    return false;
  }

  const std::string binary_path = Paths::Get().temporary_update_binary();
  unlink(binary_path.c_str());
  android::base::unique_fd fd(
      open(binary_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0755));
  if (fd == -1) {
    PLOG(ERROR) << "Failed to create " << binary_path;
    return false;
  }

  if (auto error = ExtractEntryToFile(zip, &binary_entry, fd); error != 0) {
    LOG(ERROR) << "Failed to extract " << UPDATE_BINARY_NAME << ": " << ErrorCodeString(error);
    SetFailure("The zip's installer could not be extracted; the zip is damaged.", kRedownloadHint);
    return false;
  }

  // When executing the update binary contained in the package, the arguments passed are:
  //   - the version number for this interface
  //   - an FD to which the program can write in order to update the progress bar.
  //   - the name of the package zip file.
  //   - an optional argument "retry" if this update is a retry of a failed update attempt.
  *cmd = {
    binary_path,
    std::to_string(kRecoveryApiVersion),
    std::to_string(status_fd),
    package,
  };
  if (retry_count > 0) {
    cmd->push_back("retry");
  }
  return true;
}

static void log_max_temperature(int* max_temperature, const std::atomic<bool>& logger_finished) {
  CHECK(max_temperature != nullptr);
  std::mutex mtx;
  std::unique_lock<std::mutex> lck(mtx);
  while (!logger_finished.load() &&
         finish_log_temperature.wait_for(lck, 20s) == std::cv_status::timeout) {
    *max_temperature = std::max(*max_temperature, GetMaxValueFromThermalZone());
  }
}

static bool PerformPowerwashIfRequired(ZipArchiveHandle zip, Device *device) {
  const auto payload_properties = ExtractPayloadProperties(zip);
  if (payload_properties.find("POWERWASH=1") != std::string::npos) {
    LOG(INFO) << "Payload properties has POWERWASH=1, wiping userdata...";
    return WipeData(device);
  }
  return true;
}

// If the package contains an update binary, extract it and run it.
static InstallResult TryUpdateBinary(Package* package, bool* wipe_cache,
                                     std::vector<std::string>* log_buffer, int retry_count,
                                     int* max_temperature, Device* device) {
  auto ui = device->GetUI();
  std::map<std::string, std::string> metadata;
  auto zip = package->GetZipArchiveHandle();
  if (zip == nullptr) {
    // Signature verification is off, so nothing else has opened the zip yet.
    log_buffer->push_back(android::base::StringPrintf("error: %d", kZipOpenFailure));
    SetFailure("This file is not a valid zip, or it is incomplete (a download that was cut off).",
               kRedownloadHint);
    return INSTALL_CORRUPT;
  }
  bool has_metadata = ReadMetadataFromPackage(zip, &metadata);

  const bool package_is_ab = has_metadata && get_value(metadata, "ota-type") == OtaTypeToString(OtaType::AB);
  if (package_is_ab && !IsCancelUpdateSafe(device)) {
    if (!IsCancelUpdateSafe(device)) {
      if (!ask_to_cancel_ota(device)) {
        SetFailure("Cancelled: an earlier update is still in progress on this device.",
                   "Boot the system once so it can finish, or flash again and choose Continue "
                   "to overwrite it.");
        return INSTALL_ERROR;
      }
    }
  }
  const bool package_is_brick = get_value(metadata, "ota-type") == OtaTypeToString(OtaType::BRICK);
  if (package_is_brick) {
    LOG(INFO) << "Installing a brick package";
    if (package->GetType() == PackageType::kFile &&
        package->GetPackageSize() < MEMORY_PACKAGE_LIMIT) {
      std::vector<uint8_t> content(package->GetPackageSize());
      if (package->ReadFullyAtOffset(content.data(), content.size(), 0)) {
        auto memory_package = Package::CreateMemoryPackage(std::move(content), {});
        return WipeAbDevice(device, memory_package.get()) ? INSTALL_SUCCESS : INSTALL_ERROR;
      }
    }
    if (WipeAbDevice(device, package)) return INSTALL_SUCCESS;
    SetFailure("Wiping the device with this package failed.", "See the lines above.");
    return INSTALL_ERROR;
  }
  bool device_supports_ab = android::base::GetBoolProperty("ro.build.ab_update", false);
  bool ab_device_supports_nonab = true;
  bool device_only_supports_ab = device_supports_ab && !ab_device_supports_nonab;
  bool device_supports_virtual_ab = android::base::GetBoolProperty("ro.virtual_ab.enabled", false);

  bool spl_downgrade_approved = false;
  const auto allow_spl_downgrade =
      android::base::GetBoolProperty("persist.vendor.recovery_allow_spl_downgrade", false);
  const auto current_spl = android::base::GetProperty("ro.build.version.security_patch", "");
  if (ViolatesSPLDowngrade(zip, current_spl)) {
    const auto pkg_spl = get_value(metadata, "post-security-patch-level");
    if (!allow_spl_downgrade || !ui->IsTextVisible()) {
      LOG(ERROR) << "Denying OTA because it's SPL downgrade";
      SetFailure("The package's security patch (" + pkg_spl + ") is older than the installed one (" +
                     current_spl + "). Recovery blocks security patch downgrades.",
                 "Flash a build with the same or a newer security patch.");
      return INSTALL_ERROR;
    }
    if (!ask_to_continue_spl_downgrade(device)) {
      LOG(ERROR) << "User denied SPL downgrade";
      SetFailure("Cancelled: the security patch downgrade (" + current_spl + " to " + pkg_spl +
                     ") was not confirmed.",
                 "");
      return INSTALL_ERROR;
    }
    spl_downgrade_approved = true;
  }

  static bool ab_package_installed = false;
  if (ab_package_installed) {
    if (ask_to_ab_reboot(device)) {
      return INSTALL_REBOOT_RECOVERY;
    }
    SetFailure("A build was already installed to the other slot in this session, so this zip "
               "would go to the wrong slot.",
               "Advanced > Reboot to recovery first (recovery then runs from the new slot), "
               "then flash this zip.");
    return INSTALL_ERROR;
  }

  if (package_is_ab) {
    CHECK(package->GetType() == PackageType::kFile);
  }

  // Verify against the metadata in the package first. Expects A/B metadata if:
  // Package declares itself as an A/B package
  // Package does not declare itself as an A/B package, but device only supports A/B;
  //   still calls CheckPackageMetadata to get a meaningful error message.
  if (package_is_ab || device_only_supports_ab) {
    if (!CheckPackageMetadata(metadata, OtaType::AB, ui, spl_downgrade_approved)) {
      log_buffer->push_back(android::base::StringPrintf("error: %d", kUpdateBinaryCommandFailure));
      SetFailure("The package does not match this device or build.", "See the lines above.");
      return INSTALL_ERROR;
    }
  }

  if (!package_is_ab && !logical_partitions_mapped()) {
    CreateSnapshotPartitions();
    map_logical_partitions();
  } else if (package_is_ab && device_supports_virtual_ab && logical_partitions_mapped()) {
    LOG(ERROR) << "Logical partitions are mapped. "
               << "Please reboot recovery before installing an OTA update.";
    SetFailure("Partitions are still mapped from an earlier step in this session (flashing a "
               "non-A/B zip or Mount system maps them), so an A/B package can't be installed.",
               "Advanced > Reboot to recovery, then flash the A/B package first, before other "
               "zips.");
    return INSTALL_ERROR;
  }

  ReadSourceTargetBuild(metadata, log_buffer);

  // The updater in child process writes to the pipe to communicate with recovery.
  android::base::unique_fd pipe_read, pipe_write;
  // Explicitly disable O_CLOEXEC using 0 as the flags (last) parameter to Pipe
  // so that the child updater process will recieve a non-closed fd.
  if (!android::base::Pipe(&pipe_read, &pipe_write, 0)) {
    PLOG(ERROR) << "Failed to create pipe for updater-recovery communication";
    return INSTALL_CORRUPT;
  }

  // The updater-recovery communication protocol.
  //
  //   progress <frac> <secs>
  //       fill up the next <frac> part of of the progress bar over <secs> seconds. If <secs> is
  //       zero, use `set_progress` commands to manually control the progress of this segment of the
  //       bar.
  //
  //   set_progress <frac>
  //       <frac> should be between 0.0 and 1.0; sets the progress bar within the segment defined by
  //       the most recent progress command.
  //
  //   ui_print <string>
  //       display <string> on the screen.
  //
  //   wipe_cache
  //       a wipe of cache will be performed following a successful installation.
  //
  //   clear_display
  //       turn off the text display.
  //
  //   enable_reboot
  //       packages can explicitly request that they want the user to be able to reboot during
  //       installation (useful for debugging packages that don't exit).
  //
  //   retry_update
  //       updater encounters some issue during the update. It requests a reboot to retry the same
  //       package automatically.
  //
  //   log <string>
  //       updater requests logging the string (e.g. cause of the failure).
  //

  std::string package_path = package->GetPath();

  std::vector<std::string> args;
  if (auto setup_result =
          package_is_ab
              ? SetUpAbUpdateCommands(package_path, zip, pipe_write.get(), &args)
              : SetUpNonAbUpdateCommands(package_path, zip, retry_count, pipe_write.get(), &args);
      !setup_result) {
    log_buffer->push_back(android::base::StringPrintf("error: %d", kUpdateBinaryCommandFailure));
    SetFailure("The installer could not be prepared.", kRedownloadHint);
    return INSTALL_CORRUPT;
  }

  pid_t pid = fork();
  if (pid == -1) {
    PLOG(ERROR) << "Failed to fork update binary";
    log_buffer->push_back(android::base::StringPrintf("error: %d", kForkUpdateBinaryFailure));
    SetFailure("The installer could not be started.", "Reboot to recovery and flash again.");
    return INSTALL_ERROR;
  }

  if (pid == 0) {
    umask(022);
    pipe_read.reset();

    // Convert the std::string vector to a NULL-terminated char* vector suitable for execv.
    auto chr_args = StringVectorToNullTerminatedArray(args);
    execv(chr_args[0], chr_args.data());
    // We shouldn't use LOG/PLOG in the forked process, since they may cause the child process to
    // hang. This deadlock results from an improperly copied mutex in the ui functions.
    // (Bug: 34769056)
    fprintf(stdout, "E:Can't run %s (%s)\n", chr_args[0], strerror(errno));
    _exit(EXIT_FAILURE);
  }
  pipe_write.reset();

  std::atomic<bool> logger_finished(false);
  std::thread temperature_logger(log_max_temperature, max_temperature, std::ref(logger_finished));

  *wipe_cache = false;
  bool retry_update = false;
  // update_engine_sideload reports a failure as "ui_print Error applying update: <code> (...)".
  int update_engine_error = -1;
  // Installer scripts that never send "progress" get an open-ended bar until they do.
  bool progress_scope = false;
  if (package_is_ab) {
    ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING, "Starting update_engine");
  } else {
    ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING, "Running the zip's installer script");
  }

  char buffer[1024];
  FILE* from_child = android::base::Fdopen(std::move(pipe_read), "r");
  while (fgets(buffer, sizeof(buffer), from_child) != nullptr) {
    std::string line(buffer);
    size_t space = line.find_first_of(" \n");
    std::string command(line.substr(0, space));
    if (command.empty()) continue;

    // Get rid of the leading and trailing space and/or newline.
    std::string args = space == std::string::npos ? "" : android::base::Trim(line.substr(space));

    if (command == "progress") {
      std::vector<std::string> tokens = android::base::Split(args, " ");
      double fraction;
      int seconds;
      if (tokens.size() == 2 && android::base::ParseDouble(tokens[0].c_str(), &fraction) &&
          android::base::ParseInt(tokens[1], &seconds)) {
        ui->ShowProgress(fraction, seconds);
        progress_scope = true;
      } else {
        LOG(ERROR) << "invalid \"progress\" parameters: " << line;
      }
    } else if (command == "set_progress") {
      std::vector<std::string> tokens = android::base::Split(args, " ");
      double fraction;
      if (tokens.size() == 1 && android::base::ParseDouble(tokens[0].c_str(), &fraction)) {
        if (!progress_scope) {
          ui->ShowProgress(1.0, 0);
          progress_scope = true;
        }
        ui->SetProgress(fraction);
      } else {
        LOG(ERROR) << "invalid \"set_progress\" parameters: " << line;
      }
    } else if (command == "ui_print") {
      // Keep all spaces
      args = line.substr(space + 1);
      ui->PrintOnScreenOnly("%s", args.c_str());
      fflush(stdout);
      if (package_is_ab) {
        static constexpr const char* kUpdateEngineError = "Error applying update: ";
        if (android::base::StartsWith(args, kUpdateEngineError)) {
          std::string code = args.substr(strlen(kUpdateEngineError));
          code = code.substr(0, code.find_first_not_of("0123456789"));
          if (!android::base::ParseInt(code, &update_engine_error)) update_engine_error = -1;
        } else if (android::base::StartsWith(args, "Step 1/2")) {
          ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING,
                               "Step 1 of 2: writing the new build to the other slot");
        } else if (android::base::StartsWith(args, "Step 2/2")) {
          ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING,
                               "Step 2 of 2: verifying and finalizing the other slot");
        }
      }
    } else if (command == "wipe_cache") {
      *wipe_cache = true;
    } else if (command == "clear_display") {
      ui->SetBackground(RecoveryUI::NONE);
    } else if (command == "enable_reboot") {
      // packages can explicitly request that they want the user
      // to be able to reboot during installation (useful for
      // debugging packages that don't exit).
      ui->SetEnableReboot(true);
    } else if (command == "retry_update") {
      retry_update = true;
    } else if (command == "log") {
      if (!args.empty()) {
        // Save the logging request from updater and write to last_install later.
        log_buffer->push_back(args);
      } else {
        LOG(ERROR) << "invalid \"log\" parameters: " << line;
      }
    } else {
      LOG(ERROR) << "unknown command [" << command << "]";
    }
  }
  fclose(from_child);

  int status;
  waitpid(pid, &status, 0);

  logger_finished.store(true);
  finish_log_temperature.notify_one();
  temperature_logger.join();

  if (retry_update) {
    return INSTALL_RETRY;
  }
  if (WIFEXITED(status)) {
    if (WEXITSTATUS(status) != EXIT_SUCCESS) {
      LOG(ERROR) << "Error in " << package_path << " (status " << WEXITSTATUS(status) << ")";
      if (update_engine_error >= 0) {
        std::string hint;
        std::string reason = DescribeUpdateEngineError(update_engine_error, &hint);
        SetFailure(reason + android::base::StringPrintf(" (update_engine error %d)",
                                                        update_engine_error),
                   hint);
      } else if (package_is_ab) {
        SetFailure(android::base::StringPrintf("update_engine stopped with status %d.",
                                               WEXITSTATUS(status)),
                   kRetryHint);
      } else {
        SetFailure(android::base::StringPrintf("The zip's installer script stopped with an error "
                                               "(exit code %d).",
                                               WEXITSTATUS(status)),
                   "Its own message is in the lines above. Check that the zip is meant for this "
                   "device and this Android version.");
      }
      return INSTALL_ERROR;
    }
  } else if (WIFSIGNALED(status)) {
    LOG(ERROR) << "Error in " << package_path << " (killed by signal " << WTERMSIG(status) << ")";
    SetFailure(android::base::StringPrintf("The installer crashed (signal %d).", WTERMSIG(status)),
               "Flash again; if it repeats, download the package again.");
    return INSTALL_ERROR;
  } else {
    LOG(FATAL) << "Invalid status code " << status;
  }
  if (package_is_ab) {
    ab_package_installed = true;
    PerformPowerwashIfRequired(zip, device);
    if (!ui->IsSideloadAutoReboot() && ask_to_ab_reboot(device)) {
      return INSTALL_REBOOT_RECOVERY;
    }
  }

  return INSTALL_SUCCESS;
}

static InstallResult VerifyAndInstallPackage(Package* package, bool* wipe_cache,
                                             std::vector<std::string>* log_buffer, int retry_count,
                                             int* max_temperature, Device* device) {
  auto ui = device->GetUI();
  ui->SetBackground(RecoveryUI::INSTALLING_UPDATE);
  // Signature verification below is disabled, so it gets no share of the progress bar: the bar
  // and its percentage follow the installer alone. It is open-ended until the installer sends
  // its first "progress" command.
  ui->SetProgressType(RecoveryUI::INDETERMINATE);

  /*
  if (!verify_package(package, ui)) {
    log_buffer->push_back(android::base::StringPrintf("error: %d", kZipVerificationFailure));
    if (!ui->IsTextVisible() || !ask_to_continue_unverified(ui->GetDevice())) {
        return INSTALL_CORRUPT;
    }
  }
   */

  // Verify and install the contents of the package.
  ui->Print("Installing update...\n");
  if (retry_count > 0) {
    ui->Print("Retry attempt: %d\n", retry_count);
  }
  ui->SetEnableReboot(false);
  auto result =
      TryUpdateBinary(package, wipe_cache, log_buffer, retry_count, max_temperature, device);
  ui->SetEnableReboot(true);
  ui->Print("\n");

  return result;
}

InstallResult InstallPackage(Package* package, const std::string_view package_id,
                             bool should_wipe_cache, int retry_count, Device* device) {
  auto ui = device->GetUI();
  auto start = std::chrono::system_clock::now();

  int start_temperature = GetMaxValueFromThermalZone();
  int max_temperature = start_temperature;

  InstallResult result;
  std::vector<std::string> log_buffer;

  g_failure_reason.clear();
  g_failure_hint.clear();
  ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING, "Opening the package");

  ui->Print("Supported API: %d\n", kRecoveryApiVersion);

  ui->Print("Finding update package...\n");
  LOG(INFO) << "Update package id: " << package_id;
  if (!package) {
    log_buffer.push_back(android::base::StringPrintf("error: %d", kMapFileFailure));
    SetFailure("The package could not be opened.", kRedownloadHint);
    result = INSTALL_CORRUPT;
  } else if (setup_install_mounts() != 0) {
    LOG(ERROR) << "failed to set up expected mounts for install; aborting";
    SetFailure("The partitions needed for the install could not be mounted.",
               "Reboot to recovery and flash again.");
    result = INSTALL_ERROR;
  } else {
    bool updater_wipe_cache = false;
    result = VerifyAndInstallPackage(package, &updater_wipe_cache, &log_buffer, retry_count,
                                     &max_temperature, device);
    should_wipe_cache = should_wipe_cache || updater_wipe_cache;
  }

  // Measure the time spent to apply OTA update in seconds.
  std::chrono::duration<double> duration = std::chrono::system_clock::now() - start;
  int time_total = static_cast<int>(duration.count());

  bool has_cache = volume_for_mount_point("/cache") != nullptr;
  // Skip logging the uncrypt_status on devices without /cache.
  if (has_cache) {
    static constexpr const char* UNCRYPT_STATUS = "/cache/recovery/uncrypt_status";
    if (ensure_path_mounted(UNCRYPT_STATUS) != 0) {
      LOG(WARNING) << "Can't mount " << UNCRYPT_STATUS;
    } else {
      std::string uncrypt_status;
      if (!android::base::ReadFileToString(UNCRYPT_STATUS, &uncrypt_status)) {
        PLOG(WARNING) << "failed to read uncrypt status";
      } else if (!android::base::StartsWith(uncrypt_status, "uncrypt_")) {
        LOG(WARNING) << "corrupted uncrypt_status: " << uncrypt_status;
      } else {
        log_buffer.push_back(android::base::Trim(uncrypt_status));
      }
    }
  }

  // The first two lines need to be the package name and install result.
  std::vector<std::string> log_header = {
    std::string(package_id),
    result == INSTALL_SUCCESS ? "1" : "0",
    "time_total: " + std::to_string(time_total),
    "retry: " + std::to_string(retry_count),
  };

  int end_temperature = GetMaxValueFromThermalZone();
  max_temperature = std::max(end_temperature, max_temperature);
  if (start_temperature > 0) {
    log_buffer.push_back("temperature_start: " + std::to_string(start_temperature));
  }
  if (end_temperature > 0) {
    log_buffer.push_back("temperature_end: " + std::to_string(end_temperature));
  }
  if (max_temperature > 0) {
    log_buffer.push_back("temperature_max: " + std::to_string(max_temperature));
  }

  std::string log_content =
      android::base::Join(log_header, "\n") + "\n" + android::base::Join(log_buffer, "\n") + "\n";
  const std::string& install_file = Paths::Get().temporary_install_file();
  if (!android::base::WriteStringToFile(log_content, install_file)) {
    PLOG(ERROR) << "failed to write " << install_file;
  }

  // Write a copy into last_log.
  LOG(INFO) << log_content;

  if (result == INSTALL_SUCCESS && should_wipe_cache) {
    if (!WipeCache(ui, nullptr)) {
      SetFailure("The package was installed, but wiping /cache afterwards failed.",
                 "Wipe cache from the menu.");
      result = INSTALL_ERROR;
    }
  }

  switch (result) {
    case INSTALL_SUCCESS:
    case INSTALL_REBOOT_RECOVERY:
      ui->SetInstallStatus(RecoveryUI::InstallState::SUCCESS,
                           android::base::StringPrintf("Finished in %d:%02d. Reboot to start it.",
                                                       time_total / 60, time_total % 60));
      break;
    case INSTALL_RETRY:
      ui->SetInstallStatus(RecoveryUI::InstallState::RUNNING,
                           "The installer asked for a retry; rebooting to try again");
      break;
    case INSTALL_ERROR:
    case INSTALL_CORRUPT:
      ReportInstallFailure(ui,
                           g_failure_reason.empty() ? "The install stopped with an error."
                                                    : g_failure_reason,
                           g_failure_reason.empty() ? "See the lines above." : g_failure_hint);
      break;
    default:
      ui->SetInstallStatus(RecoveryUI::InstallState::NONE, "");
      break;
  }

  return result;
}

bool verify_package(Package* package, RecoveryUI* ui) {
  static constexpr const char* CERTIFICATE_ZIP_FILE = "/system/etc/security/otacerts.zip";
  std::vector<Certificate> loaded_keys = LoadKeysFromZipfile(CERTIFICATE_ZIP_FILE);
  if (loaded_keys.empty()) {
    LOG(ERROR) << "Failed to load keys";
    return false;
  }
  LOG(INFO) << loaded_keys.size() << " key(s) loaded from " << CERTIFICATE_ZIP_FILE;

  // Verify package.
  ui->Print("Verifying update package...\n");
  auto t0 = std::chrono::system_clock::now();
  int err = verify_file(package, loaded_keys);
  std::chrono::duration<double> duration = std::chrono::system_clock::now() - t0;
  ui->Print("Update package verification took %.1f s (result %d).\n", duration.count(), err);
  if (err != VERIFY_SUCCESS) {
    LOG(ERROR) << "Signature verification failed";
    LOG(ERROR) << "error: " << kZipVerificationFailure;
    return false;
  }
  return true;
}

bool CheckPathCanonical(const std::string& path) {
  // Reject the package if the input path doesn't equal the canonicalized path.
  // e.g. /cache/../sdcard/update_package.
  std::error_code ec;
  auto canonical_path = std::filesystem::canonical(path, ec);
  if (ec) {
    LOG(ERROR) << "Failed to get canonical of " << path << ", " << ec.message();
    return false;
  }
  if (canonical_path.string() != path) {
    LOG(ERROR) << "Installation aborts. The canonical path " << canonical_path.string()
               << " doesn't equal the original path " << path;
    return false;
  }
  return true;
}

bool SetupPackageMount(const std::string& package_path, bool* should_use_fuse) {
  CHECK(should_use_fuse != nullptr);

  if (package_path.empty()) {
    return false;
  }

  *should_use_fuse = true;
  if (package_path[0] == '@') {
    auto block_map_path = package_path.substr(1);
    if (ensure_path_mounted(block_map_path) != 0) {
      LOG(ERROR) << "Failed to mount " << block_map_path;
      return false;
    }

    if (!CheckPathCanonical(block_map_path)) {
      LOG(ERROR) << "Block map path " << package_path << " not canonical, abort installation.";
      return false;
    }
    // uncrypt only produces block map only if the package stays on /data.
    *should_use_fuse = false;
    return true;
  }

  // Package is not a block map file.
  if (ensure_path_mounted(package_path) != 0) {
    LOG(ERROR) << "Failed to mount " << package_path;
    return false;
  }

  if (!CheckPathCanonical(package_path)) {
    LOG(ERROR) << "Block map path " << package_path << " not canonical, abort installation.";
    return false;
  }

  constexpr const char* CACHE_ROOT = "/cache";
  if (android::base::StartsWith(package_path, CACHE_ROOT)) {
    *should_use_fuse = false;
  }
  return true;
}

// Check if `target_token` is in string `str_list`, where `str_list` is expected to be a
// list delimited by `deliminator`
// E.X. isInStringList("a", "a|b|c|d", "|") => true
// E.X. isInStringList("abc", "abc", "|") => true
static bool isInStringList(const std::string& target_token, const std::string& str_list,
                           const std::string& deliminator) {
  if (target_token.length() > str_list.length()) {
    return false;
  } else if (target_token.length() == str_list.length() || deliminator.length() == 0) {
    return target_token == str_list;
  }
  auto&& list = android::base::Split(str_list, deliminator);
  return std::find(list.begin(), list.end(), target_token) != list.end();
}
