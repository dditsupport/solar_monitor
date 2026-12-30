import com.dangeedums.solar.cloud.FirmwareResponse
import kotlinx.serialization.json.Json
import kotlin.test.*

/** "Check for new firmware": when the app offers its Update button. */
class FirmwareResponseTest {
    private fun startable(state: String, version: String?, admin: Boolean) =
        Json.decodeFromString<FirmwareResponse>(
            """{"ok":true,"fw":{"state":"$state","text":"t","version":${version?.let { "\"$it\"" }}},"can_update":$admin}""",
        ).startable

    @Test fun `an admin can start an update, or try a failed one again`() {
        assertEquals("1.4.1", startable("available", "1.4.1", admin = true))
        assertEquals("1.4.1", startable("failed", "1.4.1", admin = true))
    }

    @Test fun `no button for owners, nor when there is nothing to start`() {
        assertNull(startable("available", "1.4.1", admin = false))
        assertNull(startable("waiting", "1.4.1", admin = true))
        for (state in listOf("current", "usb", "none")) assertNull(startable(state, null, admin = true))
    }

    @Test fun `a refusal is read too`() {
        val r = Json.decodeFromString<FirmwareResponse>("""{"ok":false,"error":"not_your_device"}""")
        assertEquals("not_your_device", r.error)
        assertNull(r.startable)
    }
}
