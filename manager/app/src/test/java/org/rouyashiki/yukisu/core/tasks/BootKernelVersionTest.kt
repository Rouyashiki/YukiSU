package org.rouyashiki.yukisu.core.tasks

import org.rouyashiki.yukisu.ui.util.parseDetectedKmi
import org.rouyashiki.yukisu.ui.util.resolveTargetKmi
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull

class BootKernelVersionTest {
    @Test
    fun selectsTheGenerationSpecificModuleFromTheKernelBanner() {
        fun scan(release: String) = BootKernelVersion.scanKmi("Linux version $release (build)\u0000".toByteArray())

        assertEquals("android17-6.18-kg5", scan("6.18.32-android17-5-g0123456789ab-4k"))
        assertEquals("android17-6.18-kg6", scan("6.18.65-android17-6-gabcdef012345"))
        assertEquals("android17-6.18-kg5", scan("6.18.32-android17-0"))
        assertEquals("android17-6.18-kg6", scan("6.18.65-android17-10"))
        assertEquals("android17-6.18-kg6", scan("6.18.65-android17"))
        assertEquals("android17-6.18-kg6", scan("6.18.65-android17-4k-gabcdef"))
        assertEquals("android17-6.18-kg6", scan("6.18.65-android17-5rc1"))
        assertEquals("android17-6.18-kg5", scan("6.18.32-android17-4-4k"))
        assertEquals("android15-6.6", scan("6.6.50-android15-8-gabcdef012345"))
    }

    @Test
    fun incompleteProbeDoesNotDefaultToTheNewestGeneration() {
        val prefix = "Linux version 6.18.32-android17"
        assertNull(BootKernelVersion.scanKmi(prefix.dropLast(1).toByteArray()))
        assertNull(BootKernelVersion.scanKmi(prefix.toByteArray()))
        assertNull(BootKernelVersion.scanKmi("$prefix-".toByteArray()))
        assertNull(BootKernelVersion.scanKmi("$prefix-4".toByteArray()))
        assertEquals("android17-6.18-kg5", BootKernelVersion.scanKmi("$prefix-5\u0000".toByteArray()))
    }

    @Test
    fun cliAcceptsOnlyAnUnambiguousSupportedGeneration() {
        val kg5 = "android17-6.18-kg5"
        val kg6 = "android17-6.18-kg6"
        assertEquals(kg5, parseDetectedKmi(listOf("log", kg5)))
        assertEquals("", parseDetectedKmi(listOf(kg5, kg6)))
        assertEquals("", parseDetectedKmi(listOf("$kg6-extra")))
        assertNull(resolveTargetKmi(kg5, listOf(kg6), customLkm = false))
        assertEquals(kg5, resolveTargetKmi(kg5, listOf(kg5, kg6), customLkm = false))
    }
}
