// SPDX-FileCopyrightText: 2026 Jon Irons <jon@irons.ws>
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <string>

namespace ota {

/**
 * Configuration supplied by the app at startup.
 *
 * baseUrl            — Base URL of the GitHub release asset directory, e.g.
 *                      "https://github.com/user/repo/releases/latest/download"
 *                      OtaPuller appends "/version.txt" and "/<firmwareFile>".
 *
 * checkIntervalS     — Seconds between automatic background checks.
 *                      Set to 0 to disable the periodic task (manual / MQTT
 *                      triggered checks via checkNow() still work).
 *                      When 0, autoUpdateEnabled and setAutoUpdateEnabled()
 *                      have no effect — there is no task running to honour
 *                      the setting.
 *
 * autoUpdateEnabled  — Default auto-update state on first boot (or when
 *                      uiSettable is false).  When uiSettable is true, a
 *                      persisted NVS value takes precedence over this default
 *                      after the first time the user toggles the setting.
 *
 * uiSettable         — When true, the firmware UI exposes a toggle and the
 *                      POST /firmware/autoUpdate API is accepted.  When false,
 *                      autoUpdateEnabled is always authoritative and the toggle
 *                      is hidden; POST /firmware/autoUpdate returns 403.
 *
 * firmwareFile       — Name of the firmware asset under baseUrl.  Defaults to
 *                      "firmware.bin".  Apps built for several boards can
 *                      publish one asset per board (e.g. "firmware-lcd35.bin")
 *                      and set this per build so each device pulls its own.
 *                      An empty string falls back to "firmware.bin".
 */
struct OtaPullConfig {
    std::string baseUrl;
    uint32_t    checkIntervalS    = 0;
    bool        autoUpdateEnabled = true;
    bool        uiSettable        = true;
    std::string firmwareFile      = "firmware.bin";
};

/**
 * Observable states of the OTA pull check state machine.
 * Written by the OTA task; read by the HTTP API handler.
 * Values are sequential so they can be indexed into a string table.
 */
enum class PullCheckState : int {
    Idle            = 0,  // no check in progress
    Checking        = 1,  // fetching version.txt
    UpToDate        = 2,  // version matched, nothing to do
    Downloading     = 3,  // user confirmed; esp_https_ota() in progress
    Error           = 4,  // any failure
    UpdateAvailable = 5,  // newer version found; awaiting user confirmation
};

/**
 * Pull-based OTA updater.
 *
 * Typical usage
 * ─────────────
 *   // In app startup, after Wi-Fi is confirmed up:
 *   ota::OtaPuller::init({
 *       .baseUrl        = "https://github.com/user/repo/releases/latest/download",
 *       .checkIntervalS = 3600,
 *   });
 *   ota::OtaPuller::start();   // starts the periodic background task
 *
 * The base URL can be overridden at runtime via setBaseUrl() — the new value
 * is persisted to NVS and survives reboots.  The compiled-in default from
 * OtaPullConfig is used when no NVS override exists.
 *
 * No ESP-IDF types appear in this header.
 */
class OtaPuller {
  public:
    /**
     * Initialise with the app-supplied default config.
     * Loads a previously saved NVS URL override if one exists; falls back to
     * config.baseUrl otherwise.  Must be called before start() or checkNow().
     */
    static void init(const OtaPullConfig& config);

    /**
     * Start the background periodic-check FreeRTOS task.
     * No-op if config.checkIntervalS == 0.
     */
    static void start();

    /**
     * Perform an immediate version check.
     *
     * - Fetches {baseUrl}/version.txt over HTTPS.
     * - Compares with the running firmware version.
     * - If up to date: sets state to UpToDate and returns true.
     * - If newer: sets state to UpdateAvailable (message = remote version)
     *   and returns true.  The download does NOT start automatically —
     *   call applyUpdate() after the user confirms.
     * - On any network or flash error: sets state to Error and returns false.
     */
    static bool checkNow();

    /**
     * Download and flash the pending update found by checkNow().
     * Must only be called when checkState() == UpdateAvailable.
     * Reboots the device on success.  Does not return on success.
     * Sets state to Error and returns false on failure.
     */
    static bool applyUpdate();

    /**
     * Cancel a pending update (UpdateAvailable → Idle).
     * No-op if the current state is not UpdateAvailable.
     */
    static void cancelUpdate();

    /**
     * Persist a new base URL to NVS, replacing the compiled-in default.
     * Takes effect immediately for subsequent checkNow() calls.
     */
    static bool setBaseUrl(const std::string& url);

    /** Return the currently active base URL (NVS override or compiled default). */
    static std::string getBaseUrl();

    // ── Auto-update enable/disable ────────────────────────────────────────

    /** Return whether automatic update checks are currently enabled. */
    static bool isAutoUpdateEnabled();

    /**
     * Return whether the auto-update setting is UI-settable.
     * Reflects the value of OtaPullConfig::uiSettable supplied to init().
     * When false, setAutoUpdateEnabled() is a no-op and the POST
     * /firmware/autoUpdate route returns 403.
     */
    static bool isUiSettable();

    /**
     * Enable or disable automatic update checks and persist the choice to NVS.
     * No-op (returns false) when isUiSettable() is false.
     * Takes effect immediately — the next scheduled or manual check honours
     * the new value without requiring a reboot.
     */
    static bool setAutoUpdateEnabled(bool enabled);

    // ── Pull-check status (safe to call from any task) ────────────────────

    /**
     * Set state to Checking before spawning the check task, so that the very
     * first status poll after a manual checkUpdate request sees the right state
     * rather than Idle.
     */
    static void markCheckStarted();

    /** Return the current check state. */
    static PullCheckState checkState();

    /**
     * Return the current check message.
     * Meaningful when state is UpToDate (contains the remote version string)
     * or Error (contains a short description of the failure).
     * Empty for all other states.
     */
    static const char* checkMessage();

    /**
     * Return bytes of firmware written so far.
     * Meaningful when state is Downloading; zero otherwise.
     */
    static size_t downloadedBytes();

    /**
     * Return total firmware size in bytes from the HTTP Content-Length header.
     * Available after the first status poll once downloading has begun.
     * Zero if the server did not provide Content-Length.
     */
    static size_t totalBytes();
};

} // namespace ota
