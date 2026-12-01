package org.rouyashiki.yukisu.ui.webui

import android.webkit.JavascriptInterface
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.rouyashiki.yukisu.ui.webui.file.KsuIO
import org.rouyashiki.yukisu.ui.webui.pm.KsuPm
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNotNull

class WebUIBridgeTest {
    @Test
    fun bothWebViewBridgesExposeFileAndPackageApis() {
        for (bridge in listOf(WebViewInterface::class.java, WebUIXBridge::class.java)) {
            for ((name, type) in mapOf("io" to KsuIO::class.java, "pm" to KsuPm::class.java)) {
                val method = bridge.getMethod(name)
                assertEquals(type, method.returnType)
                assertNotNull(method.getAnnotation(JavascriptInterface::class.java))
            }
        }
    }

    @Test
    fun moduleInfoMatchesInstalledDirectoryAndPreservesConfigOverrides() {
        val listJson = """
            [
              {
                "id": "declared.id",
                "dir_id": "installed.dir",
                "name": "Zygisk Next",
                "description": "[active] 4 modules",
                "managedFeatures": "su_compat",
                "moduleDir": "/spoofed"
              }
            ]
        """.trimIndent()
        val parsed = Json.parseToJsonElement(
            buildModuleInfoJson(listJson, "/data/adb/modules/installed.dir")
        ).jsonObject
        assertEquals("/data/adb/modules/installed.dir", parsed["moduleDir"]?.jsonPrimitive?.content)
        assertEquals("declared.id", parsed["id"]?.jsonPrimitive?.content)
        assertEquals("installed.dir", parsed["dir_id"]?.jsonPrimitive?.content)
        assertEquals("[active] 4 modules", parsed["description"]?.jsonPrimitive?.content)
        assertEquals("su_compat", parsed["managedFeatures"]?.jsonPrimitive?.content)

        val legacy = Json.parseToJsonElement(
            buildModuleInfoJson(
                """[{"id":"legacy.id","dir_id":null,"description":"Legacy"}]""",
                "/data/adb/modules/legacy.id",
            )
        ).jsonObject
        assertEquals("Legacy", legacy["description"]?.jsonPrimitive?.content)
    }
}
