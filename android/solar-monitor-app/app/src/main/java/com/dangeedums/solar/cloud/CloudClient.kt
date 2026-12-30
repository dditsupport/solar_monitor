package com.dangeedums.solar.cloud

import io.ktor.client.HttpClient
import io.ktor.client.call.body
import io.ktor.client.engine.cio.CIO
import io.ktor.client.plugins.HttpTimeout
import io.ktor.client.plugins.contentnegotiation.ContentNegotiation
import io.ktor.client.plugins.cookies.HttpCookies
import io.ktor.client.plugins.defaultRequest
import io.ktor.client.request.forms.submitForm
import io.ktor.client.request.get
import io.ktor.client.request.header
import io.ktor.client.request.parameter
import io.ktor.client.request.post
import io.ktor.client.request.setBody
import io.ktor.client.statement.HttpResponse
import io.ktor.http.ContentType
import io.ktor.http.HttpHeaders
import io.ktor.http.Parameters
import io.ktor.http.contentType
import io.ktor.serialization.kotlinx.json.json
import kotlinx.serialization.json.Json

/**
 * Talks to the /api endpoints. One instance per app process; cookies
 * persist for the lifetime of this object (cleared on logout). The base URL
 * is user-settable from the Cloud Login screen so the same APK works against
 * staging/prod/self-hosted MilesWeb installs.
 */
class CloudClient(
    /** Persistent cookie store. Survives app restarts so the user stays signed in. */
    private val cookieStorage: PersistentCookieStorage,
) {
    private val json = Json {
        ignoreUnknownKeys = true
        coerceInputValues = true
    }

    @Volatile var baseUrl: String = "https://solar.aromen.biz"
        private set

    /** CSRF token returned by /api/login.php. Sent as X-CSRF on state-changing calls. */
    @Volatile var csrf: String = ""
        private set

    fun setBaseUrl(url: String) {
        baseUrl = url.trimEnd('/')
    }

    private val http = HttpClient(CIO) {
        install(ContentNegotiation) { json(json) }
        install(HttpCookies) { storage = cookieStorage }
        install(HttpTimeout) {
            requestTimeoutMillis  = 15_000
            connectTimeoutMillis  = 10_000
            socketTimeoutMillis   = 15_000
        }
        defaultRequest {
            header(HttpHeaders.Accept, "application/json")
        }
        expectSuccess = false
    }

    suspend fun login(username: String, password: String): LoginResponse {
        val resp: HttpResponse = http.submitForm(
            url = "$baseUrl/api/login.php",
            formParameters = Parameters.build {
                append("username", username)
                append("password", password)
            },
        )
        val parsed: LoginResponse = resp.body()
        parsed.csrf?.let { csrf = it }
        return parsed
    }

    /** Ensure we have a CSRF token loaded. Fetches one via /csrf.php if the
     *  session cookie is still valid but we haven't asked yet (e.g. cold-start
     *  with persisted cookies). No-op if CSRF is already cached. */
    private suspend fun ensureCsrf() {
        if (csrf.isBlank()) refreshCsrf()
    }

    /** Register/claim a device for the current logged-in user. */
    suspend fun claimDevice(
        deviceId: String,
        friendlyName: String,
        location: String? = null,
        capacityKw: Double? = null,
        notes: String? = null,
    ): ClaimDeviceResponse {
        ensureCsrf()
        val resp: HttpResponse = http.submitForm(
            url = "$baseUrl/api/claim_device.php",
            formParameters = Parameters.build {
                append("device_id",     deviceId)
                append("friendly_name", friendlyName)
                if (location != null)   append("location",    location)
                if (capacityKw != null) append("capacity_kw", capacityKw.toString())
                if (notes != null)      append("notes",       notes)
            },
        ) {
            header("X-CSRF", csrf)
        }
        return resp.body()
    }

    /**
     * Clears a device's stored readings on the server while leaving it
     * registered. Pairs with the app's "Erase device data" action: the
     * firmware's seq counter restarts at 1 after an NVS wipe, and stale rows
     * would otherwise shadow every new reading (see reset_device_data.php).
     */
    suspend fun resetDeviceData(deviceId: String): ResetDeviceDataResponse {
        ensureCsrf()
        val resp: HttpResponse = http.submitForm(
            url = "$baseUrl/api/reset_device_data.php",
            formParameters = Parameters.build {
                append("device_id", deviceId)
            },
        ) {
            header("X-CSRF", csrf)
        }
        return resp.body()
    }

    /** Asks the website whether there is newer firmware for this device. */
    suspend fun checkFirmware(deviceId: String): FirmwareResponse = firmware("check_firmware", deviceId)

    /** Offers the newer firmware to the device at its next Wi-Fi sync. Admins only. */
    suspend fun updateFirmware(deviceId: String): FirmwareResponse = firmware("update_firmware", deviceId)

    private suspend fun firmware(action: String, deviceId: String): FirmwareResponse {
        ensureCsrf()
        return http.submitForm(
            url = "$baseUrl/api/manage_devices.php",
            formParameters = Parameters.build {
                append("action", action)
                append("device_id", deviceId)
            },
        ) {
            header("X-CSRF", csrf)
        }.body()
    }

    suspend fun logout(): Boolean {
        val resp: HttpResponse = http.post("$baseUrl/api/logout.php") {
            header("Accept", "application/json")
        }
        // Clear the local cookie storage and CSRF token even if the server
        // request failed (offline logout). Otherwise the dead session cookie
        // keeps getting sent on every subsequent call.
        cookieStorage.clear()
        csrf = ""
        return resp.status.value in 200..299
    }

    /**
     * Registered friendly names for the given device_ids. Needs no session,
     * so the app can label a freshly-added device before the user has signed
     * in on the Cloud tab. Unknown ids are absent from the returned map.
     */
    suspend fun deviceNames(deviceIds: List<String>): DeviceNamesResponse =
        http.get("$baseUrl/api/device_names.php") {
            parameter("device_ids", deviceIds.joinToString(","))
        }.body()

    suspend fun devices(): DevicesResponse =
        http.get("$baseUrl/api/devices.php").body()

    /** Refresh the CSRF token using the existing session cookie. No-op if not logged in. */
    suspend fun refreshCsrf(): String? {
        val resp: CsrfResponse = runCatching {
            http.get("$baseUrl/api/csrf.php").body<CsrfResponse>()
        }.getOrElse { return null }
        if (resp.ok && !resp.csrf.isNullOrBlank()) {
            csrf = resp.csrf
            return resp.csrf
        }
        return null
    }

    /**
     * @param aggregate one of "raw", "hourly", "daily", "monthly"
     * @param fromIso optional ISO-8601 local time (omit for endpoint default)
     */
    suspend fun readings(
        deviceId: String,
        aggregate: String,
        fromIso: String? = null,
        toIso: String? = null,
    ): ReadingsResponse = http.get("$baseUrl/api/readings.php") {
        parameter("device_id", deviceId)
        parameter("aggregate", aggregate)
        if (fromIso != null) parameter("from", fromIso)
        if (toIso   != null) parameter("to", toIso)
    }.body()

    /**
     * Used by the BLE-relay path: forwards rows received over BLE to the
     * same endpoint the firmware would have used directly over Wi-Fi.
     *
     * Uses the session cookie + X-CSRF of the Cloud tab's sign-in.
     */
    suspend fun ingest(payload: IngestPayload): IngestResponse {
        // CSRF might not be loaded on a cold start with persisted cookies.
        ensureCsrf()
        val resp: HttpResponse = http.post("$baseUrl/api/ingest.php") {
            contentType(ContentType.Application.Json)
            if (csrf.isNotBlank())  header("X-CSRF", csrf)
            setBody(payload)
        }
        return resp.body()
    }
}
