import com.dangeedums.solar.ble.LiveReadings
import kotlinx.serialization.json.Json
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNull
import kotlin.test.assertTrue

/** The texts are what build_live_json() in ble_service.cpp sends. */
class LiveReadingsTest {
    private val json = Json { ignoreUnknownKeys = true }   // as in SolarGatt
    private fun parse(s: String) = json.decodeFromString(LiveReadings.serializer(), s)

    @Test fun `all values`() {
        val l = parse("""{"pzem":"ok","v":230.1,"i":0.512,"w":117.4,"wh":1234,"pf":0.98,"hz":50.0,""" +
                      """"age":1,"coin_v":3.01,"rtc":"ok","rtc_epoch":1767000000}""")
        assertTrue(l.pzemOk)
        assertEquals(listOf(230.1, 0.512, 117.4, 1234.0, 0.98, 50.0, 3.01),
                     listOf(l.volts, l.amps, l.watts, l.wattHours, l.powerFactor, l.hertz, l.coinCellV))
        assertEquals(1767000000, l.rtcEpoch)
    }

    @Test fun `before the first good PZEM read`() {
        val l = parse("""{"pzem":"no_response","rtc":"not_found","rtc_epoch":0}""")
        assertFalse(l.pzemOk)
        assertNull(l.volts); assertNull(l.ageSec); assertNull(l.coinCellV)
    }

    @Test fun `old values are not shown as good`() =
        assertFalse(parse("""{"pzem":"no_response","v":230.1,"age":90,"rtc":"ok","rtc_epoch":1}""").pzemOk)

    @Test fun `an unauthenticated read has no values`() =
        assertFalse(parse("""{"error":"unauthorized"}""").pzemOk)
}
