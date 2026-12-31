package org.rouyashiki.yukisu.ui.screen

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.time.Instant
import java.time.ZoneId

class SulogCompatTest {
    @Test
    fun formatsUnixEpochTimestampInTargetZone() {
        val instant = Instant.parse("2026-12-31T12:34:56.789Z")
        val tsNs = (instant.toEpochMilli() * 1_000_000L + 999_999L).toString()

        assertEquals(
            "2026-12-31 12:34:56",
            parseUpstreamSulogTimestamp(tsNs, zoneId = ZoneId.of("UTC")),
        )
        assertEquals(
            "2026-12-31 20:34:56",
            parseUpstreamSulogTimestamp(tsNs, zoneId = ZoneId.of("Asia/Shanghai")),
        )
    }

    @Test
    fun rejectsMissingInvalidNegativeAndOutOfRangeTimestamps() {
        val utc = ZoneId.of("UTC")
        assertNull(parseUpstreamSulogTimestamp(null, zoneId = utc))
        assertNull(parseUpstreamSulogTimestamp("", zoneId = utc))
        assertNull(parseUpstreamSulogTimestamp("abc", zoneId = utc))
        assertNull(parseUpstreamSulogTimestamp("-1", zoneId = utc))
        assertNull(parseUpstreamSulogTimestamp("9223372036854775808", zoneId = utc))
    }

    @Test
    fun formatsEpochZeroAndSmallTimestampsDirectly() {
        val utc = ZoneId.of("UTC")
        assertEquals("1970-01-01 00:00:00", parseUpstreamSulogTimestamp("0", zoneId = utc))
        assertEquals("1970-01-01 00:01:05", parseUpstreamSulogTimestamp("65000000000", zoneId = utc))
    }

    @Test
    fun parsesEntriesDirectlyWithoutAnchorRewriting() {
        val utc = ZoneId.of("UTC")
        val anchorWallMs = Instant.parse("2026-12-31T10:00:10Z").toEpochMilli()
        val earlyRtcNs = Instant.parse("1970-05-01T00:00:00Z").toEpochMilli() * 1_000_000L
        val unixEventNs = Instant.parse("2026-12-31T12:00:00Z").toEpochMilli() * 1_000_000L
        val logContent = listOf(
            "type=daemon_start boot_id=\"boot-1\" wall_time_ms=$anchorWallMs elapsed_ms=10000",
            "ts_ns=$earlyRtcNs seq=1 type=root_execve uid=0 pid=100 comm=\"sh\" file=\"/system/bin/id\" retval=0",
            "type=daemon_time_sync boot_id=\"boot-1\" wall_time_ms=$anchorWallMs elapsed_ms=12000 reason=clock_ready",
            "ts_ns=$unixEventNs seq=2 type=dropped dropped=3 first_seq=2 last_seq=4",
        ).joinToString("\n")

        val entries = parseSulogEntries(logContent, zoneId = utc)
        assertEquals(4, entries.size)
        assertEquals("", entries[0].timestamp)
        assertEquals("1970-05-01 00:00:00", entries[1].timestamp)
        assertEquals("", entries[2].timestamp)
        assertEquals("2026-12-31 12:00:00", entries[3].timestamp)

        val unanchoredSlice = "ts_ns=$unixEventNs seq=5 type=sucompat uid=2000 pid=200 comm=\"sh\" retval=0"
        val unanchoredEntries = parseSulogEntries(unanchoredSlice, zoneId = utc)
        assertEquals(1, unanchoredEntries.size)
        assertEquals("2026-12-31 12:00:00", unanchoredEntries[0].timestamp)
    }
}
