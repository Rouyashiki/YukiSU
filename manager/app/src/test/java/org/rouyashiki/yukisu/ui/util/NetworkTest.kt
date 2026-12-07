package org.rouyashiki.yukisu.ui.util

import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import okhttp3.OkHttpClient
import okhttp3.Request
import org.junit.Test
import java.net.InetAddress
import java.net.ServerSocket
import kotlin.test.assertTrue

class NetworkTest {
    @Test
    fun cancellingAPendingReadCancelsTheHttpCall() = runBlocking {
        val loopback = InetAddress.getByName("127.0.0.1")
        ServerSocket(0, 1, loopback).use { server ->
            server.soTimeout = 5_000
            val call = OkHttpClient().newCall(Request.Builder().url("http://127.0.0.1:${server.localPort}/").build())
            val reader = launch(start = CoroutineStart.UNDISPATCHED) {
                call.readResponse { it.body.string() }
            }
            server.accept().use {
                reader.cancelAndJoin()
                assertTrue(call.isCanceled())
            }
        }
    }
}
