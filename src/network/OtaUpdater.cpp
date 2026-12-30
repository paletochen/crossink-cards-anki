#ifdef SIMULATOR
#include "OtaUpdater.h"

bool OtaUpdater::isUpdateNewer() const { return false; }
const std::string& OtaUpdater::getLatestVersion() const { return latestVersion; }
OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() { return NO_UPDATE; }
OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback, void*, std::atomic<bool>*) { return NO_UPDATE; }
#else
#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <ReleaseJsonParser.h>
#if defined(FREEINK_NET_WOLFSSL)
#include <SecureHttpClient.h>
#endif
#include <strings.h>

#include <cstring>
#include <utility>

#include "AppVersion.h"
#include "FirmwareFlasher.h"
#include "OtaUpdater.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "network/HttpDownloader.h"
#include "network/WifiPowerSaveGuard.h"

namespace {
#ifndef CROSSINK_OTA_RELEASE_URL
#define CROSSINK_OTA_RELEASE_URL "https://api.github.com/repos/paletochen/crossink-cards-anki/releases/latest"
#endif

constexpr char latestReleaseUrl[] = CROSSINK_OTA_RELEASE_URL;

#ifdef CROSSINK_FIRMWARE_DEVICE_TYPE
constexpr char firmwareAssetStem[] = "firmware-" CROSSINK_FIRMWARE_DEVICE_TYPE;
constexpr char firmwareAssetName[] = "firmware-" CROSSINK_FIRMWARE_DEVICE_TYPE ".bin";
#else
constexpr char firmwareAssetStem[] = "firmware";
constexpr char firmwareAssetName[] = "firmware.bin";
#endif

constexpr char binSuffix[] = ".bin";
constexpr size_t VERSION_SEGMENT_COUNT = 5;
constexpr size_t OTA_PROGRESS_UPDATE_BYTES = 64 * 1024;
constexpr char OTA_STAGE_DIR[] = "/.crosspoint";
constexpr char OTA_STAGE_PATH[] = "/.crosspoint/ota-update.bin";

struct ParsedVersion {
  int segments[VERSION_SEGMENT_COUNT] = {0, 0, 0, 0, 0};
  bool valid = false;
  bool releaseCandidate = false;
};

bool isDigit(const char c) { return c >= '0' && c <= '9'; }

bool startsWithNumberAfterOptionalV(const char* version) {
  if (version == nullptr) return false;
  if ((version[0] == 'v' || version[0] == 'V') && isDigit(version[1])) return true;
  return isDigit(version[0]);
}

bool containsRcMarker(const char* version) {
  if (version == nullptr) return false;
  for (const char* p = version; p[0] != '\0' && p[1] != '\0' && p[2] != '\0'; ++p) {
    if (p[0] == '-' && (p[1] == 'r' || p[1] == 'R') && (p[2] == 'c' || p[2] == 'C')) {
      return true;
    }
  }
  return false;
}

ParsedVersion parseVersion(const char* version) {
  ParsedVersion parsed;
  if (!startsWithNumberAfterOptionalV(version)) return parsed;

  const char* p = version;
  if (p[0] == 'v' || p[0] == 'V') ++p;

  size_t segmentIndex = 0;
  while (segmentIndex < VERSION_SEGMENT_COUNT) {
    if (!isDigit(*p)) return parsed;

    int value = 0;
    while (isDigit(*p)) {
      value = value * 10 + (*p - '0');
      ++p;
    }
    parsed.segments[segmentIndex] = value;
    ++segmentIndex;

    if (*p != '.' && *p != '-' && *p != '_') break;
    ++p;
  }

  parsed.valid = (segmentIndex > 0);
  parsed.releaseCandidate = containsRcMarker(version);
  return parsed;
}

int compareVersions(const char* latestVersion, const char* currentVersion) {
  const ParsedVersion latest = parseVersion(latestVersion);
  const ParsedVersion current = parseVersion(currentVersion);
  if (!latest.valid || !current.valid) return 0;

  for (size_t i = 0; i < VERSION_SEGMENT_COUNT; ++i) {
    if (latest.segments[i] != current.segments[i]) {
      return latest.segments[i] > current.segments[i] ? 1 : -1;
    }
  }

  if (current.releaseCandidate && !latest.releaseCandidate) return 1;
  return 0;
}

bool startsWith(const char* value, const char* prefix) {
  if (value == nullptr || prefix == nullptr) return false;
  const size_t prefixLength = strlen(prefix);
  return strncmp(value, prefix, prefixLength) == 0;
}

char lowerHex(const uint8_t value) {
  return value < 10 ? static_cast<char>('0' + value) : static_cast<char>('a' + value - 10);
}

char asciiLower(const char c) { return (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c; }

bool isHexChar(const char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

bool isSha256Hex(const char* value) {
  if (value == nullptr || strlen(value) != 64) return false;
  for (size_t i = 0; i < 64; ++i) {
    if (!isHexChar(value[i])) return false;
  }
  return true;
}

bool sha256Matches(const uint8_t digest[32], const char* expectedHex) {
  if (!isSha256Hex(expectedHex)) return false;

  for (size_t i = 0; i < 32; ++i) {
    const char high = lowerHex((digest[i] >> 4) & 0x0F);
    const char low = lowerHex(digest[i] & 0x0F);
    if (high != asciiLower(expectedHex[i * 2]) || low != asciiLower(expectedHex[i * 2 + 1])) return false;
  }
  return true;
}

bool isHttpUrl(const std::string& url) { return url.rfind("http://", 0) == 0; }

bool endsWith(const char* value, const char* suffix) {
  if (value == nullptr || suffix == nullptr) return false;
  const size_t valueLength = strlen(value);
  const size_t suffixLength = strlen(suffix);
  if (suffixLength > valueLength) return false;
  return strcmp(value + valueLength - suffixLength, suffix) == 0;
}

bool isMatchingFirmwareAssetName(const char* assetName) {
  if (assetName == nullptr) return false;
  if (!endsWith(assetName, binSuffix)) return false;
  if (strcmp(assetName, firmwareAssetName) == 0) return true;
  if (strcmp(assetName, "firmware.bin") == 0) return true;
  if (startsWith(assetName, "crossink-cards")) return true;
  if (startsWith(assetName, firmwareAssetStem) && assetName[strlen(firmwareAssetStem)] == '-') return true;
  return false;
}

/*
 * When esp_crt_bundle.h included, it is pointing wrong header file
 * which is something under WifiClientSecure because of our framework based on arduno platform.
 * To manage this obstacle, don't include anything, just extern and it will point correct one.
 */
extern "C" {
extern esp_err_t esp_crt_bundle_attach(void* conf);
}

size_t totalBytesReceived = 0;

struct OtaInstallContext {
  size_t* processedSize = nullptr;
  size_t totalSize = 0;
  size_t lastProgressBytes = 0;
  int lastReportedPct = -1;
  OtaUpdater::ProgressCallback onProgress = nullptr;
  void* progressCtx = nullptr;
};

esp_err_t release_manifest_event_handler(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
  if (event->data_len <= 0) return ESP_OK;

  auto* parser = static_cast<ReleaseJsonParser*>(event->user_data);
  if (parser == nullptr) {
    LOG_ERR("OTA", "HTTP client parser missing");
    return ESP_ERR_INVALID_ARG;
  }

  totalBytesReceived += static_cast<size_t>(event->data_len);
  parser->feed(static_cast<const char*>(event->data), event->data_len);
  return ESP_OK;
}

void notifyOtaProgress(OtaInstallContext* ctx, const bool force) {
  if (ctx == nullptr || ctx->onProgress == nullptr || ctx->processedSize == nullptr || ctx->totalSize == 0) return;

  const size_t processed = *ctx->processedSize;
  const int pct = static_cast<int>(static_cast<uint64_t>(processed) * 100 / ctx->totalSize);
  if (force || pct != ctx->lastReportedPct || processed - ctx->lastProgressBytes >= OTA_PROGRESS_UPDATE_BYTES) {
    ctx->lastReportedPct = pct;
    ctx->lastProgressBytes = processed;
    ctx->onProgress(ctx->progressCtx);
  }
}

}  // namespace

OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() {
  WifiPowerSaveGuard wifiPowerSaveGuard;

  updateAvailable = false;
  latestVersion.clear();
  otaUrl.clear();
  otaSha256.clear();
  otaSize = 0;
  processedSize = 0;
  totalSize = 0;

  esp_err_t esp_err;
  ReleaseJsonParser releaseParser(isMatchingFirmwareAssetName);

  totalBytesReceived = 0;
  lastErrorDetail.clear();
  LOG_INF("OTA", "Checking for update (current: %s) from %s (heap=%u maxAlloc=%u)", AppVersion::version(),
          latestReleaseUrl, ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  esp_http_client_config_t client_config = {};
  client_config.url = latestReleaseUrl;
  client_config.event_handler = release_manifest_event_handler;
  // 4096 holds the API response headers; the body streams through the parser
  // in chunks so RX needn't be larger. TX only carries our GET.
  client_config.buffer_size = 4096;
  client_config.buffer_size_tx = 1024;
  client_config.timeout_ms = 30000;
  client_config.user_data = &releaseParser;
  client_config.crt_bundle_attach = esp_crt_bundle_attach;
  client_config.max_redirection_count = 5;
  client_config.keep_alive_enable = false;

  bool manifestFetched = false;
  esp_http_client_handle_t client_handle = esp_http_client_init(&client_config);
  if (client_handle) {
    esp_err = esp_http_client_set_header(client_handle, "User-Agent", AppVersion::userAgent());
    if (esp_err == ESP_OK) {
      esp_err = esp_http_client_set_header(client_handle, "Accept", "application/vnd.github.v3+json");
    }
    if (esp_err == ESP_OK) {
      esp_err = esp_http_client_perform(client_handle);
      const int statusCode = esp_http_client_get_status_code(client_handle);
      const int64_t contentLength = esp_http_client_get_content_length(client_handle);
      LOG_INF("OTA", "HTTP perform completed: err=%s, status=%d, content_length=%lld, rx=%zu",
              esp_err_to_name(esp_err), statusCode, contentLength, totalBytesReceived);

      if (esp_err == ESP_OK && statusCode >= 200 && statusCode < 300 && totalBytesReceived > 0) {
        manifestFetched = true;
      } else if (statusCode == 403) {
        lastErrorDetail = "GitHub rate limit (403)";
      } else if (esp_err != ESP_OK) {
        lastErrorDetail = "Check failed: " + std::string(esp_err_to_name(esp_err));
      } else {
        lastErrorDetail = "HTTP status " + std::to_string(statusCode);
      }
    } else {
      LOG_ERR("OTA", "esp_http_client_set_header failed: %s", esp_err_to_name(esp_err));
      lastErrorDetail = "Header error: " + std::string(esp_err_to_name(esp_err));
    }
    esp_http_client_cleanup(client_handle);
  } else {
    LOG_ERR("OTA", "HTTP client handle allocation failed");
    lastErrorDetail = "HTTP client init failed";
  }

#if defined(FREEINK_NET_WOLFSSL)
  if (!manifestFetched) {
    LOG_INF("OTA", "esp_http_client check failed (%s); falling back to wolfSSL SecureHttpClient",
            lastErrorDetail.c_str());
    releaseParser.reset();
    totalBytesReceived = 0;

    freeink::SecureHttpClient http;
    http.setTimeout(30000);
    http.setInsecure();
    http.setFollowRedirects(5);
    http.setReuse(false);
    http.setUserAgent(AppVersion::userAgent());
    http.addHeader("Accept", "application/vnd.github.v3+json");

    if (http.begin(latestReleaseUrl)) {
      const int status = http.GET([&releaseParser](const uint8_t* data, const size_t len) {
        totalBytesReceived += len;
        releaseParser.feed(reinterpret_cast<const char*>(data), len);
        return true;
      });

      LOG_INF("OTA", "wolfSSL check completed: status=%d, rx=%zu, complete=%d", status, totalBytesReceived,
              http.responseComplete() ? 1 : 0);

      if (status >= 200 && status < 300 && totalBytesReceived > 0) {
        manifestFetched = true;
        lastErrorDetail.clear();
      } else if (status == 403) {
        lastErrorDetail = "GitHub rate limit (403)";
      } else if (status < 0) {
        lastErrorDetail = "Check failed: wolfSSL TLS";
      } else {
        lastErrorDetail = "HTTP status " + std::to_string(status);
      }
    } else {
      LOG_ERR("OTA", "wolfSSL rejected URL: %s", latestReleaseUrl);
      lastErrorDetail = "Invalid OTA URL";
    }
  }
#endif

  if (!manifestFetched) {
    LOG_ERR("OTA", "Failed to retrieve release manifest: %s", lastErrorDetail.c_str());
    return HTTP_ERROR;
  }

  LOG_INF("OTA", "Response received: %zu bytes total. Parser: tag=%s firmware=%s", totalBytesReceived,
          releaseParser.foundTag() ? "yes" : "no", releaseParser.foundFirmware() ? "yes" : "no");

  if (!releaseParser.foundTag()) {
    LOG_ERR("OTA", "No tag_name in release JSON");
    lastErrorDetail = "No tag in release JSON";
    return JSON_PARSE_ERROR;
  }

  latestVersion = releaseParser.getTagName();

  if (!releaseParser.foundFirmware()) {
    LOG_ERR("OTA", "No matching %s asset found for release %s", firmwareAssetStem, latestVersion.c_str());
    lastErrorDetail = "No firmware asset in release";
    return NO_UPDATE;
  }

  otaUrl = releaseParser.getFirmwareUrl();
  otaSha256 = releaseParser.getFirmwareSha256();
  otaSize = releaseParser.getFirmwareSize();
  totalSize = otaSize;
  updateAvailable = true;

  LOG_INF("OTA", "Found update: tag=%s size=%zu sha256=%s", latestVersion.c_str(), otaSize,
          otaSha256.empty() ? "missing" : "present");
  LOG_INF("OTA", "Firmware URL: %s", otaUrl.c_str());
  return OK;
}

bool OtaUpdater::isUpdateNewer() const {
  if (!updateAvailable || latestVersion.empty()) {
    return false;
  }

  const char* latestStr = latestVersion.c_str();
  if (latestStr[0] == 'v' || latestStr[0] == 'V') ++latestStr;

  const char* currentStr = AppVersion::version();
  if (currentStr[0] == 'v' || currentStr[0] == 'V') ++currentStr;

  if (strcmp(latestStr, currentStr) == 0) {
    return false;
  }

  const ParsedVersion parsedLatest = parseVersion(latestVersion.c_str());
  const ParsedVersion parsedCurrent = parseVersion(AppVersion::version());

  if (parsedLatest.valid && parsedCurrent.valid) {
    const int comparison = compareVersions(latestVersion.c_str(), AppVersion::version());
    LOG_DBG("OTA", "Version comparison latest=%s current=%s result=%d", latestVersion.c_str(), AppVersion::version(),
            comparison);
    // If parsed versions match numerically (e.g. same release numbers), it is not a newer update
    return comparison > 0;
  }

  // Fallback for unparseable versions: if string without leading 'v' differs, offer update
  return strcmp(latestStr, currentStr) != 0;
}

const std::string& OtaUpdater::getLatestVersion() const { return latestVersion; }

OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback onProgress, void* ctx,
                                                      std::atomic<bool>* cancelRequested) {
  const auto isCancellationRequested = [cancelRequested]() -> bool {
    return cancelRequested != nullptr && cancelRequested->load(std::memory_order_relaxed);
  };

  lastErrorDetail.clear();
  if (!isUpdateNewer()) {
    lastErrorDetail = "No newer update";
    return UPDATE_OLDER_ERROR;
  }

  if (isCancellationRequested()) {
    lastErrorDetail = "Cancelled";
    return CANCELLED_ERROR;
  }
  const bool hasManifestSha256 = isSha256Hex(otaSha256.c_str());
  if (!otaSha256.empty() && !hasManifestSha256) {
    LOG_ERR("OTA", "Refusing firmware with invalid manifest sha256");
    lastErrorDetail = "Invalid manifest sha256";
    return JSON_PARSE_ERROR;
  }
  if (isHttpUrl(otaUrl) && !hasManifestSha256) {
    LOG_ERR("OTA", "Refusing HTTP firmware URL without manifest sha256");
    lastErrorDetail = "HTTP URL without sha256";
    return JSON_PARSE_ERROR;
  }

  processedSize = 0;

  const esp_partition_t* updatePartition = esp_ota_get_next_update_partition(nullptr);
  if (updatePartition == nullptr || updatePartition == esp_ota_get_running_partition()) {
    LOG_ERR("OTA", "No OTA update partition found");
    lastErrorDetail = "No OTA partition";
    return INTERNAL_UPDATE_ERROR;
  }

  if (otaSize > 0 && otaSize > updatePartition->size) {
    LOG_ERR("OTA", "Firmware too large: %zu > %zu", otaSize, updatePartition->size);
    lastErrorDetail = "Firmware too large";
    return INTERNAL_UPDATE_ERROR;
  }
  // OTA reports download and flash as one unit of work, so the progress bar
  // advances monotonically instead of reaching 100% at staging and restarting.
  size_t stagingWork = otaSize;
  totalSize = stagingWork > 0 ? stagingWork * 2 : 0;
  OtaInstallContext installCtx;
  installCtx.processedSize = &processedSize;
  installCtx.totalSize = totalSize;
  installCtx.onProgress = onProgress;
  installCtx.progressCtx = ctx;

  WifiPowerSaveGuard wifiPowerSaveGuard;

  // Keep the image on SD until its chip metadata, integrity trailer, manifest
  // digest, and board tag have all passed validation. In particular, do not
  // erase or write the OTA partition while the tag may still be later in the
  // image's .rodata.
  if (!Storage.ensureDirectoryExists(OTA_STAGE_DIR)) {
    LOG_ERR("OTA", "Failed to create OTA staging directory: %s", OTA_STAGE_DIR);
    lastErrorDetail = "SD staging dir failed";
    return INTERNAL_UPDATE_ERROR;
  }
  Storage.remove(OTA_STAGE_PATH);

  // Avoid a whole-card free-space scan on the loop task. The staging download
  // checks writes; only a complete, validated image can reach the flash step.

  HttpDownloader::DownloadOptions downloadOptions;
  downloadOptions.shouldCancel = isCancellationRequested;
  // wolfSSL currently has no CA bundle, so only use it when the trusted release
  // manifest supplied a digest that pins the firmware bytes. If wolfSSL fails
  // (e.g. Azure CDN redirect or low heap), fall back to ESP_HTTP before aborting.
  if (hasManifestSha256) downloadOptions.transport = HttpDownloader::Transport::WOLFSSL;
  LOG_INF("OTA", "Staging firmware download (%s): url=%s heap=%u maxAlloc=%u",
          downloadOptions.transport == HttpDownloader::Transport::WOLFSSL ? "wolfSSL" : "ESP_HTTP", otaUrl.c_str(),
          ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  auto transferResult = HttpDownloader::downloadToFile(
      otaUrl, OTA_STAGE_PATH,
      [&](const size_t downloaded, const size_t total) {
        if (stagingWork == 0 && total > 0) {
          stagingWork = total;
          totalSize = stagingWork * 2;
          installCtx.totalSize = totalSize;
        }
        processedSize = downloaded;
        notifyOtaProgress(&installCtx, false);
      },
      nullptr, "", "", downloadOptions);

  if (transferResult != HttpDownloader::OK && downloadOptions.transport == HttpDownloader::Transport::WOLFSSL &&
      !isCancellationRequested()) {
    LOG_INF("OTA", "wolfSSL staging download failed (result=%d); retrying with ESP_HTTP transport",
            static_cast<int>(transferResult));
    Storage.remove(OTA_STAGE_PATH);
    processedSize = 0;
    downloadOptions.transport = HttpDownloader::Transport::ESP_HTTP;
    transferResult = HttpDownloader::downloadToFile(
        otaUrl, OTA_STAGE_PATH,
        [&](const size_t downloaded, const size_t total) {
          if (stagingWork == 0 && total > 0) {
            stagingWork = total;
            totalSize = stagingWork * 2;
            installCtx.totalSize = totalSize;
          }
          processedSize = downloaded;
          notifyOtaProgress(&installCtx, false);
        },
        nullptr, "", "", downloadOptions);
  }

  if (transferResult != HttpDownloader::OK) {
    if (transferResult == HttpDownloader::ABORTED || isCancellationRequested()) {
      LOG_INF("OTA", "Update cancelled");
      lastErrorDetail = "Cancelled";
      return CANCELLED_ERROR;
    }
    if (transferResult == HttpDownloader::INSUFFICIENT_SPACE) {
      LOG_ERR("OTA", "Insufficient SD card space for OTA staging");
      lastErrorDetail = "SD card full";
      return SD_CARD_FULL_ERROR;
    }
    LOG_ERR("OTA", "Firmware download failed after %zu/%zu bytes (err=%d)", processedSize, totalSize,
            static_cast<int>(transferResult));
    lastErrorDetail = "Download failed (code " + std::to_string(static_cast<int>(transferResult)) + ")";
    return HTTP_ERROR;
  }

  HalFile stagedFile;
  if (!Storage.openFileForRead("OTA", OTA_STAGE_PATH, stagedFile) || !stagedFile) {
    LOG_ERR("OTA", "Failed to open staged firmware: %s", OTA_STAGE_PATH);
    lastErrorDetail = "Cannot open staged file";
    Storage.remove(OTA_STAGE_PATH);
    return INTERNAL_UPDATE_ERROR;
  }

  firmware_flash::ValidatedImage image;
  const auto validationResult = firmware_flash::validateOpenImageFile(stagedFile, updatePartition->size, image);
  if (validationResult != firmware_flash::Result::OK) {
    LOG_ERR("OTA", "Staged firmware validation failed: %s", firmware_flash::resultName(validationResult));
    lastErrorDetail = std::string("Validation: ") + firmware_flash::resultName(validationResult);
    stagedFile.close();
    Storage.remove(OTA_STAGE_PATH);
    if (validationResult == firmware_flash::Result::BAD_CHIP ||
        validationResult == firmware_flash::Result::WRONG_BOARD) {
      return WRONG_DEVICE_ERROR;
    }
    if (validationResult == firmware_flash::Result::BAD_SHA || validationResult == firmware_flash::Result::BAD_CHECKSUM)
      return HASH_MISMATCH_ERROR;
    return validationResult == firmware_flash::Result::OOM ? OOM_ERROR : INTERNAL_UPDATE_ERROR;
  }

  const size_t stagedSize = image.size;
  if (otaSize > 0 && stagedSize != otaSize) {
    LOG_ERR("OTA", "Firmware size mismatch: got %zu, expected %zu", stagedSize, otaSize);
    lastErrorDetail = "Size mismatch";
    stagedFile.close();
    Storage.remove(OTA_STAGE_PATH);
    return INTERNAL_UPDATE_ERROR;
  }

  // Pin the very same digest the flasher checks against the inactive slot.
  if (hasManifestSha256 && !sha256Matches(image.sha256, otaSha256.c_str())) {
    LOG_ERR("OTA", "Staged firmware did not match the release manifest");
    lastErrorDetail = "SHA256 mismatch";
    stagedFile.close();
    Storage.remove(OTA_STAGE_PATH);
    return HASH_MISMATCH_ERROR;
  }
  // This call is the first operation that can erase/write the OTA partition.
  // The file passed all checks immediately above, including the board tag.
  if (stagingWork == 0) stagingWork = stagedSize;
  processedSize = stagingWork;
  totalSize = stagingWork + stagedSize;
  installCtx.totalSize = totalSize;
  const auto flashResult = firmware_flash::flashValidatedFile(
      stagedFile, image,
      [](const size_t written, const size_t total, void* context) {
        auto* install = static_cast<OtaInstallContext*>(context);
        const size_t stagingBytes = install->totalSize > total ? install->totalSize - total : 0;
        *install->processedSize = stagingBytes + written;
        notifyOtaProgress(install, false);
      },
      &installCtx);
  stagedFile.close();
  Storage.remove(OTA_STAGE_PATH);
  if (flashResult != firmware_flash::Result::OK) {
    LOG_ERR("OTA", "Firmware flash failed: %s", firmware_flash::resultName(flashResult));
    lastErrorDetail = std::string("Flash: ") + firmware_flash::resultName(flashResult);
    if (flashResult == firmware_flash::Result::BAD_SHA) return HASH_MISMATCH_ERROR;
    return flashResult == firmware_flash::Result::OOM ? OOM_ERROR : INTERNAL_UPDATE_ERROR;
  }

  notifyOtaProgress(&installCtx, true);
  LOG_INF("OTA", "Update completed: %zu bytes", processedSize);
  return OK;
}
#endif
