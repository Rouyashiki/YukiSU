package org.rouyashiki.yukisu.update

import android.app.Application
import android.content.Context
import org.bouncycastle.asn1.sec.SECObjectIdentifiers
import org.bouncycastle.bcpg.ArmoredOutputStream
import org.bouncycastle.bcpg.HashAlgorithmTags
import org.bouncycastle.bcpg.PublicKeyAlgorithmTags
import org.bouncycastle.bcpg.PublicKeyPacket
import org.bouncycastle.bcpg.sig.KeyFlags
import org.bouncycastle.crypto.generators.ECKeyPairGenerator
import org.bouncycastle.crypto.params.ECKeyGenerationParameters
import org.bouncycastle.crypto.params.ECNamedDomainParameters
import org.bouncycastle.jce.ECNamedCurveTable
import org.bouncycastle.openpgp.PGPException
import org.bouncycastle.openpgp.PGPKeyPair
import org.bouncycastle.openpgp.PGPKeyRingGenerator
import org.bouncycastle.openpgp.PGPPublicKeyRingCollection
import org.bouncycastle.openpgp.PGPSignature
import org.bouncycastle.openpgp.PGPSignatureGenerator
import org.bouncycastle.openpgp.PGPSignatureSubpacketGenerator
import org.bouncycastle.openpgp.PGPUtil
import org.bouncycastle.openpgp.operator.bc.BcKeyFingerprintCalculator
import org.bouncycastle.openpgp.operator.bc.BcPGPContentSignerBuilder
import org.bouncycastle.openpgp.operator.bc.BcPGPDigestCalculatorProvider
import org.bouncycastle.openpgp.operator.bc.BcPGPKeyPair
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.util.ReflectionHelpers
import org.rouyashiki.yukisu.KernelSUApplication
import org.rouyashiki.yukisu.ksuApp
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets
import java.security.SecureRandom
import java.util.Base64
import java.util.Date
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = Application::class)
class CiUpdateSignatureVerificationTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val payload = "yukisu-ci-update-test-payload\n".toByteArray(StandardCharsets.UTF_8)

    @Before
    fun prepareApplication() {
        ksuApp = KernelSUApplication().apply {
            ReflectionHelpers.callInstanceMethod<Void>(
                this,
                "attachBaseContext",
                ReflectionHelpers.ClassParameter.from(Context::class.java, context),
            )
        }
    }

    @Test
    fun bundledPublicKeyPinsOnlyTheNistP521CiKeyAndV2Endpoints() {
        val keyRings = context.assets.open("ci-update-public-key.asc").use { input ->
            PGPPublicKeyRingCollection(
                PGPUtil.getDecoderStream(input),
                BcKeyFingerprintCalculator(),
            )
        }
        val rings = keyRings.keyRings.asSequence().toList()
        assertEquals(1, rings.size)

        val ring = rings.single()
        assertEquals(
            "1917AD3567B48E939E55CA84CF8A8C17092FAA10",
            CiUpdateManager.PRIMARY_KEY_FINGERPRINT,
        )
        assertEquals(
            setOf("E8FC863C4CE036A4EB0A770B48926F583409B7A6"),
            CiUpdateManager.ALLOWED_SIGNING_SUBKEY_FINGERPRINTS,
        )
        assertEquals(CiUpdateManager.PRIMARY_KEY_FINGERPRINT, ring.publicKey.fingerprint.toHex())
        assertFalse(ring.publicKey.hasRevocation())

        val subkeys = ring.publicKeys.asSequence().associateBy { it.fingerprint.toHex() }
        assertFalse("71B2B58C2A543472BE0DA0D8F580A2CEEF67DC98" in subkeys)
        assertFalse("C09CE484EEA3F2D88E9CDCC8EBDB0D663D7AB2F6" in subkeys)

        val signingSubkey = assertNotNull(subkeys["E8FC863C4CE036A4EB0A770B48926F583409B7A6"])
        assertFalse(signingSubkey.isMasterKey)
        assertFalse(signingSubkey.hasRevocation())
        assertTrue(signingSubkey.validSeconds > 0L)

        val verifier = NistP521PgpContentVerifierProvider
            .get(PublicKeyAlgorithmTags.ECDSA, HashAlgorithmTags.SHA512)
            .build(signingSubkey)
        assertEquals(signingSubkey.keyID, verifier.keyID)

        assertEquals(
            "https://yukisuupdates.rouyashiki.org/v2/ci-update.json",
            privateConst("PAGES_METADATA_URL"),
        )
        assertEquals(
            "https://yukisuupdates.rouyashiki.org/v2/ci-update.sig",
            privateConst("PAGES_METADATA_SIGNATURE_URL"),
        )
        assertEquals(
            "https://yukisuupdates.rouyashiki.org/v2/Manager-arm64-v8a.zip",
            privateConst("PAGES_ARCHIVE_URL"),
        )
        assertEquals(
            "https://nightly.link/Rouyashiki/YukiSU/workflows/build-manager/main/Manager-update-metadata-v2.zip",
            privateConst("NIGHTLY_METADATA_URL"),
        )
        assertEquals(
            "https://nightly.link/Rouyashiki/YukiSU/workflows/build-manager/main/Manager-arm64-v8a-v2.zip",
            privateConst("NIGHTLY_ARCHIVE_URL"),
        )
    }

    @Test
    fun acceptsValidGnuPgNistP521DetachedSignature() {
        verifyFixture(
            publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
            data = payload,
            signature = decodeB64(SIG_VALID_P521_B64),
            primaryFpr = P521_PRIMARY_FPR,
            allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR),
        )
    }

    @Test
    fun rejectsTamperedPayload() {
        val tampered = payload.copyOf().also { it[0] = (it[0].toInt() xor 0x01).toByte() }
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
                data = tampered,
                signature = decodeB64(SIG_VALID_P521_B64),
                primaryFpr = P521_PRIMARY_FPR,
                allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsUnauthorizedSiblingSubkeyOnSamePrimaryRing() {
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = decodeB64(SIG_OTHER_SUBKEY_P521_B64),
                primaryFpr = P521_PRIMARY_FPR,
                allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsWrongPrimaryKeyFingerprint() {
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = decodeB64(SIG_VALID_P521_B64),
                primaryFpr = "0".repeat(40),
                allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsEd25519SignatureDowngrade() {
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = ED25519_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = decodeB64(SIG_ED25519_B64),
                primaryFpr = ED25519_PRIMARY_FPR,
                allowedSubkeys = setOf(ED25519_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsEcdsaSignatureOnNonP521Curve() {
        assertFailsWith<PGPException> {
            verifyFixture(
                publicKeyAsc = P256_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = decodeB64(SIG_P256_B64),
                primaryFpr = P256_PRIMARY_FPR,
                allowedSubkeys = setOf(P256_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsCanonicalTextSignature() {
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = decodeB64(SIG_TEXTMODE_P521_B64),
                primaryFpr = P521_PRIMARY_FPR,
                allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsConcatenatedSignaturePackets() {
        val valid = decodeB64(SIG_VALID_P521_B64)
        val combined = valid + decodeB64(SIG_OTHER_SUBKEY_P521_B64)
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = P521_TEST_PUBLIC_KEY_ASC,
                data = payload,
                signature = combined,
                primaryFpr = P521_PRIMARY_FPR,
                allowedSubkeys = setOf(P521_ALLOWED_SUBKEY_FPR, P521_OTHER_SUBKEY_FPR),
            )
        }
    }

    @Test
    fun rejectsNonSha512DigestAndOutOfBoundsTimestamps() {
        val createdAt = Date(System.currentTimeMillis() - 120_000L)
        val generated = generateSyntheticP521Ring(createdAt, validSeconds = 60L)

        val sha256Sig = signSynthetic(
            subkey = generated.signingSubkey,
            data = payload,
            hashAlgorithm = HashAlgorithmTags.SHA256,
            signatureTime = Date(createdAt.time + 10_000L),
        )
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = generated.publicKeyAsc,
                data = payload,
                signature = sha256Sig,
                primaryFpr = generated.primaryFingerprint,
                allowedSubkeys = setOf(generated.subkeyFingerprint),
            )
        }

        val beforeCreationSig = signSynthetic(
            subkey = generated.signingSubkey,
            data = payload,
            hashAlgorithm = HashAlgorithmTags.SHA512,
            signatureTime = Date(createdAt.time - 10_000L),
        )
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = generated.publicKeyAsc,
                data = payload,
                signature = beforeCreationSig,
                primaryFpr = generated.primaryFingerprint,
                allowedSubkeys = setOf(generated.subkeyFingerprint),
            )
        }

        val expiredKeySig = signSynthetic(
            subkey = generated.signingSubkey,
            data = payload,
            hashAlgorithm = HashAlgorithmTags.SHA512,
            signatureTime = Date(createdAt.time + 90_000L),
        )
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = generated.publicKeyAsc,
                data = payload,
                signature = expiredKeySig,
                primaryFpr = generated.primaryFingerprint,
                allowedSubkeys = setOf(generated.subkeyFingerprint),
            )
        }

        val futureRing = generateSyntheticP521Ring(createdAt, validSeconds = 86_400L)
        val futureSig = signSynthetic(
            subkey = futureRing.signingSubkey,
            data = payload,
            hashAlgorithm = HashAlgorithmTags.SHA512,
            signatureTime = Date(System.currentTimeMillis() + 60L * 60 * 1000),
        )
        assertFailsWith<IllegalStateException> {
            verifyFixture(
                publicKeyAsc = futureRing.publicKeyAsc,
                data = payload,
                signature = futureSig,
                primaryFpr = futureRing.primaryFingerprint,
                allowedSubkeys = setOf(futureRing.subkeyFingerprint),
            )
        }
    }

    private fun verifyFixture(
        publicKeyAsc: String,
        data: ByteArray,
        signature: ByteArray,
        primaryFpr: String,
        allowedSubkeys: Set<String>,
    ) {
        CiUpdateManager.verifyDetachedSignature(
            context = context,
            keyRingInput = ByteArrayInputStream(publicKeyAsc.toByteArray(StandardCharsets.US_ASCII)),
            data = ByteArrayInputStream(data),
            signatureInput = ByteArrayInputStream(signature),
            expectedPrimaryFingerprint = primaryFpr,
            allowedSubkeyFingerprints = allowedSubkeys,
        )
    }

    private fun privateConst(name: String): String =
        CiUpdateManager::class.java.getDeclaredField(name).apply { isAccessible = true }
            .get(CiUpdateManager) as String

    private fun decodeB64(value: String): ByteArray = Base64.getDecoder().decode(value)

    private fun ByteArray.toHex(): String = joinToString("") { "%02X".format(it) }

    private data class SyntheticRing(
        val publicKeyAsc: String,
        val primaryFingerprint: String,
        val subkeyFingerprint: String,
        val signingSubkey: PGPKeyPair,
    )

    private fun generateSyntheticP521Ring(createdAt: Date, validSeconds: Long): SyntheticRing {
        val spec = ECNamedCurveTable.getParameterSpec("secp521r1")
        val domain = ECNamedDomainParameters(
            SECObjectIdentifiers.secp521r1,
            spec.curve,
            spec.g,
            spec.n,
            spec.h,
        )
        val generator = ECKeyPairGenerator().apply {
            init(ECKeyGenerationParameters(domain, SecureRandom()))
        }
        val masterPair = BcPGPKeyPair(
            PublicKeyPacket.VERSION_4,
            PublicKeyAlgorithmTags.ECDSA,
            generator.generateKeyPair(),
            createdAt,
        )
        val subkeyPair = BcPGPKeyPair(
            PublicKeyPacket.VERSION_4,
            PublicKeyAlgorithmTags.ECDSA,
            generator.generateKeyPair(),
            createdAt,
        ).asSubkey(BcKeyFingerprintCalculator())
        val masterSubpackets = PGPSignatureSubpacketGenerator().apply {
            setKeyFlags(false, KeyFlags.CERTIFY_OTHER)
        }
        val subkeySubpackets = PGPSignatureSubpacketGenerator().apply {
            setKeyFlags(false, KeyFlags.SIGN_DATA)
            setKeyExpirationTime(false, validSeconds)
        }
        val ringGenerator = PGPKeyRingGenerator(
            PGPSignature.POSITIVE_CERTIFICATION,
            masterPair,
            "Synthetic Test <synthetic@example.invalid>",
            BcPGPDigestCalculatorProvider().get(HashAlgorithmTags.SHA1),
            masterSubpackets.generate(),
            null,
            BcPGPContentSignerBuilder(PublicKeyAlgorithmTags.ECDSA, HashAlgorithmTags.SHA512),
            null,
        )
        ringGenerator.addSubKey(subkeyPair, subkeySubpackets.generate(), null)
        val publicRing = ringGenerator.generatePublicKeyRing()
        val armored = ByteArrayOutputStream().also { raw ->
            ArmoredOutputStream(raw).use { publicRing.encode(it) }
        }.toString(StandardCharsets.US_ASCII)

        return SyntheticRing(
            publicKeyAsc = armored,
            primaryFingerprint = publicRing.publicKey.fingerprint.toHex(),
            subkeyFingerprint = subkeyPair.publicKey.fingerprint.toHex(),
            signingSubkey = subkeyPair,
        )
    }

    private fun signSynthetic(
        subkey: PGPKeyPair,
        data: ByteArray,
        hashAlgorithm: Int,
        signatureTime: Date,
    ): ByteArray {
        val sigGen = PGPSignatureGenerator(
            BcPGPContentSignerBuilder(PublicKeyAlgorithmTags.ECDSA, hashAlgorithm),
            subkey.publicKey,
        )
        sigGen.init(PGPSignature.BINARY_DOCUMENT, subkey.privateKey)
        sigGen.setHashedSubpackets(
            PGPSignatureSubpacketGenerator().apply {
                setSignatureCreationTime(false, signatureTime)
                setIssuerFingerprint(false, subkey.publicKey)
            }.generate()
        )
        sigGen.update(data)
        return sigGen.generate().encoded
    }

    companion object {
        private const val P521_PRIMARY_FPR = "7CE5974D5481A82184860532C14B1DDD07B245F7"
        private const val P521_ALLOWED_SUBKEY_FPR = "E08C239E58DD0E3C9C26DDFD575223F8F9955671"
        private const val P521_OTHER_SUBKEY_FPR = "60326400CC440AF6E88662841D6BBEF2A71AFD32"
        private const val P521_TEST_PUBLIC_KEY_ASC =
            "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n" +
                "mJMEaxW2chMFK4EEACMEIwQBWzmPj+/YHljqhWdJo2eyMz6Np4FZYEdMUMa91Hqo\n" +
                "PliIhD/U5fjr652JZPVy7FBv5Lqudxwf2SX5jIsBNtcMBa4Asi4xSPDI07501SJx\n" +
                "dkKiI/iLJlaZvH6IeW+uyrIT1eX+a8eE57u/b/eUAoOsXRYrDVzd8PqccCOMgx+l\n" +
                "f0UwQgG0I1Rlc3QgUHJpbWFyeSA8dGVzdEBleGFtcGxlLmludmFsaWQ+iPkEExMK\n" +
                "AF0WIQR85ZdNVIGoIYSGBTLBSx3dB7JF9wUCaxW2chsUgAAAAAAEAA5tYW51Miwy\n" +
                "LjUrMS4xMiwyLDECGwEFCQPCZwAFCwkIBwICIgIGFQoJCAsCBBYCAwECHgcCF4AA\n" +
                "CgkQwUsd3QeyRfeM7gIJAXijHkrrWxfh5B+raIaku/g3QaS5yuzOpwBkGq2HS7l5\n" +
                "tnvo3DdMbHJi/rsvPw1xwWt5tZ938tXBjx4ltbij3AwuAgkBLMBZpQ0JmbegoXOf\n" +
                "a8O4UPY1dTbP01m4xHuE9MzbBICPq6kxuK91Zt3+XV0JvmIH1+jOXhEzdKolP3z2\n" +
                "kK7wLOC4kwRrFbZyEwUrgQQAIwQjBADyC3xK8HFn3s7W3Pom9KIZVvJ4QQP/869q\n" +
                "4LdBSOlmaa2GU4sgBbLm4Hpoxbh8JznEzIevpC/AnFCq/bZXOqNphQBv9pA9b6FQ\n" +
                "U1yYgLRoj2EghX75xqn0z8d8BUQbLFKOcIil+sJQkg7WTY+DMtAjGNzQxZ53F7zd\n" +
                "n3NGeq2R1FlY74kBlgQYEwoAQhYhBHzll01UgaghhIYFMsFLHd0HskX3BQJrFbZy\n" +
                "GxSAAAAAAAQADm1hbnUyLDIuNSsxLjEyLDIsMQIbAgUJAeEzgADECRDBSx3dB7JF\n" +
                "97kgBBkTCgAdFiEE4IwjnljdDjycJt39V1Ij+PmVVnEFAmsVtnIACgkQV1Ij+PmV\n" +
                "VnFHtAIJAYerTMOg4gxy+jMJj+WIr47Bbo+gzLP5A8rPBVr6pP8riVKoyXumX5on\n" +
                "qWsJJVZIMtOaGs+CIeuHxVKp/xO//Jd9AgiuJSBm5i4GpgioHD+y9RVYUaVNj7TZ\n" +
                "EbabqEjnK1jTP6LIOqBxP97XqOUx2SWjr5qeIceGpKj8ikkFze+VSM2ZMwlCAgiV\n" +
                "K6FTEJMen7L2BI0VSTSTkbJx9POammRnyELEq2LJX0mujrkCPV/0LaDMCvQlWtiF\n" +
                "RWSIHodDkFI7LrlPkz+rCAIHWsqJnljryZcYWkBPWZlz9LQY1isotKGOdVrGDgFg\n" +
                "eOktB9HjLlSC1Ql5Rruc4OxOlpQjVBFF00hAad0SP6mnnTG4kwRrFbZyEwUrgQQA\n" +
                "IwQjBAAzHvfdomb717777ldwiy8ZLuKWgIjhjR/KjVrGp8MUkIUNLJ4LH7C5yZMc\n" +
                "KfDvuVl5IZRtAVp+iACQVUOHYu+zCQB3+xFBNc4Wy+8SYxo50MfDvT3w705zk+p9\n" +
                "0CQPa3q8mw+XrpbFgDMq88aRTFHCxjG6MIBNFgZ7De0SR0iphBWQhYkBmQQYEwoA\n" +
                "QhYhBHzll01UgaghhIYFMsFLHd0HskX3BQJrFbZyGxSAAAAAAAQADm1hbnUyLDIu\n" +
                "NSsxLjEyLDIsMQIbAgUJAeEzgADFCRDBSx3dB7JF97ogBBkTCgAdFiEEYDJkAMxE\n" +
                "CvbohmKEHWu+8qca/TIFAmsVtnIACgkQHWu+8qca/TINGQIJAcU3xzqU1hexh2ao\n" +
                "6Cmn9xdiaIM5YOohWlZWq9b9rtmdXt/SyMMThDBH9WQhhxCHA67aquZT/5eZ+j37\n" +
                "VcOmXhlfAgkBZbgURVFOhHiC51O3DyOzJpG+gz5zMYWFqoarhILDqw0GXS7NCVLf\n" +
                "owZ3og+rJlYg25SckXRC4rLIJcJi2HKDVpO/VwIJAegEW2t8zyvGHQnCCXsFFAsD\n" +
                "DiSWoWmL3I9X8h5t+Q65kiFpHA73UGOUvuoVEvEHUdrE7ZpmQsnvsfP1xhDfbput\n" +
                "AgkBZeN1YRIF42YB7KRRQ4utS1AMaQPRkTz+7EHwyJ/yho8WTGhbZMWYFciiVPNK\n" +
                "F487DBS395swezCzmqI7kLMLDPg=\n" +
                "=jf3p\n" +
                "-----END PGP PUBLIC KEY BLOCK-----\n"
        private const val SIG_VALID_P521_B64 =
            "iNQEABMKADkWIQTgjCOeWN0OPJwm3f1XUiP4+ZVWcQUCaxW2cxsUgAAAAAAEAA5tYW51MiwyLjUrMS4xMiwyLDEACgkQV1Ij+PmVVnFmPwIJAZ8LNLK4l73z/N5/qMT8BMwOxnPzvGzWOy0hpflcz7/ymFy4Y0nU+Qx4lCfuA1kYGsfRnzuXASk78TFTrbO3BnkgAgita0yhqA9vCPzGU7d//v+F0yRlwWMLRI78sEcu9xqbeB5I6zpfOI00SjCokEk5NEa6lh9u+RWiq+1HKWyHRIx5DQ=="
        private const val SIG_OTHER_SUBKEY_P521_B64 =
            "iNMEABMKADkWIQRgMmQAzEQK9uiGYoQda77ypxr9MgUCaxW2cxsUgAAAAAAEAA5tYW51MiwyLjUrMS4xMiwyLDEACgkQHWu+8qca/TKFUwII2VvMKWKIsiGSxBA8kdFQo0nMMK1PzKvjhUxCs4txdixigomOQMKbbBu/dOXkdvCmfCpOoGt9finqoJL8gQic8IsCB1RPY3IbwQJQyQ9XExbYNMtquRbOBIytaDKXzJiIsfjQESG4vxS5/vV2bN8X8DfNQKIQBtVyNtxgb2aG3+maRpTE"
        private const val SIG_TEXTMODE_P521_B64 =
            "iNQEARMKADkWIQTgjCOeWN0OPJwm3f1XUiP4+ZVWcQUCaxW2cxsUgAAAAAAEAA5tYW51MiwyLjUrMS4xMiwyLDEACgkQV1Ij+PmVVnG1ggIIw9qmLbUEpXWLV60ZcElYmugo0qDmagjoEUyz1hvqYWc0T7PwtKnyqOV+GvZnoUMu5a5sFo2kabIhAc05qby/y+YCCQHYIFX1HOK5XxkqKEEnCAdtNSYfTkj+uppp62gDiHeqwp0FpjXK0Il/LrSkEd6I3RBr1iOAuaQJBIOTWvg1KjbT0Q=="

        private const val P256_PRIMARY_FPR = "5D1EE3F62463D57A1C84A7B8F22707848FA305B2"
        private const val P256_SUBKEY_FPR = "87D5B296A0344767A2623AE9E71A846344DE7672"
        private const val P256_TEST_PUBLIC_KEY_ASC =
            "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n" +
                "mFIEaxW2cxMIKoZIzj0DAQcCAwQoCiVSxGRbjKYXH0Up+uFxS21bDvtG2BmzglVf\n" +
                "vMdaiUlb0u/4Wb13NBx5A9YxzrucoIbspCxzyZj2oZBJYLRvtCBQMjU2IFRlc3Qg\n" +
                "PHAyNTZAZXhhbXBsZS5pbnZhbGlkPoi1BBMTCABdFiEEXR7j9iRj1XochKe48icH\n" +
                "hI+jBbIFAmsVtnMbFIAAAAAABAAObWFudTIsMi41KzEuMTIsMiwxAhsBBQkB4TOA\n" +
                "BQsJCAcCAiICBhUKCQgLAgQWAgMBAh4HAheAAAoJEPInB4SPowWyAqEA/ikjBJjF\n" +
                "o3BfLpFWBTq8HA0k3k10easTmflAy+a82R8XAP91op01wAdMjlC9bBClBQgcLQvR\n" +
                "uj9zaUbqs/4vjgP00rhSBGsVtnMTCCqGSM49AwEHAgME0W2naAXRf4osUH0sBRyo\n" +
                "1SQDKHl95RX6Pu/GWsk5AWI95/XJ52Z8NjarlUIBS+J2c5/hQJnm2IQI5L8r5SdH\n" +
                "BIkBEQQYEwgAQhYhBF0e4/YkY9V6HISnuPInB4SPowWyBQJrFbZzGxSAAAAAAAQA\n" +
                "Dm1hbnUyLDIuNSsxLjEyLDIsMQIbAgUJAeEzgACBCRDyJweEj6MFsnYgBBkTCAAd\n" +
                "FiEEh9WylqA0R2eiYjrp5xqEY0TednIFAmsVtnMACgkQ5xqEY0TednLktgD9EatM\n" +
                "rxHKtHqBeNTfWCY0WUOXb6n0kbHLCTU18rxAWbABAOL5lmVurLvfWya/v9OHyrko\n" +
                "GKOuIRwn4PKS35e3+fJuYGYBALr/ojQgnLbnTaLcaLdtDDUwoVmAk9Gif10QDWQM\n" +
                "x1ZLAQDezL47hXDhiJxk1u3cZj6rE7T9XJaJBm5aY7wth0EA7w==\n" +
                "=Egg2\n" +
                "-----END PGP PUBLIC KEY BLOCK-----\n"
        private const val SIG_P256_B64 =
            "iJEEABMKADkWIQSH1bKWoDRHZ6JiOunnGoRjRN52cgUCaxW2cxsUgAAAAAAEAA5tYW51MiwyLjUrMS4xMiwyLDEACgkQ5xqEY0TednJZiQD/Tp7EkJ+unhSEMVKYYXsZD9z39c3AvCz9WSapy1qGqDAA/0YISEGdEwskdQ1CJulPd8fnQzGZh6GnKzfoZ+3V8Fy5"

        private const val ED25519_PRIMARY_FPR = "DC0BF5174EE5877C596A5C8AD1101E8118ACD640"
        private const val ED25519_SUBKEY_FPR = "70D3786183FDEF7C63F84CF7E44A7F63F0C304C8"
        private const val ED25519_TEST_PUBLIC_KEY_ASC =
            "-----BEGIN PGP PUBLIC KEY BLOCK-----\n\n" +
                "mDMEaxW2cxYJKwYBBAHaRw8BAQdAtyXG7+wFsCKmTGxsSJ+fEicCWjEA+NsILf3Q\n" +
                "wGFJ9pW0IUVkMjU1MTkgVGVzdCA8ZWRAZXhhbXBsZS5pbnZhbGlkPoi1BBMWCgBd\n" +
                "FiEE3Av1F07lh3xZalyK0RAegRis1kAFAmsVtnMbFIAAAAAABAAObWFudTIsMi41\n" +
                "KzEuMTIsMiwxAhsBBQkB4TOABQsJCAcCAiICBhUKCQgLAgQWAgMBAh4HAheAAAoJ\n" +
                "ENEQHoEYrNZAugEA/AmN9QkOo59D6CNOdelwstYmeBgblrcec1eougTBGeF6AQD3\n" +
                "scq4uH2QsFytAXsO50KNxpJh0Ru8g6xNzlsZwol9B7gzBGsVtnMWCSsGAQQB2kcP\n" +
                "AQEHQC8VY/muxL+6CbfRw+DAHimw+EtHJ+FBDGvyjdeBBdD8iQERBBgWCgBCFiEE\n" +
                "3Av1F07lh3xZalyK0RAegRis1kAFAmsVtnMbFIAAAAAABAAObWFudTIsMi41KzEu\n" +
                "MTIsMiwxAhsCBQkB4TOAAIEJENEQHoEYrNZAdiAEGRYKAB0WIQRw03hhg/3vfGP4\n" +
                "TPfkSn9j8MMEyAUCaxW2cwAKCRDkSn9j8MMEyA9qAP0Y0BIhCTUnQfYBuDefRl0v\n" +
                "ajEqlinskB/nphFVF8phhQEA//5+brPf2XhbRZZtzaSKARRVvDUR5XhvYVH2ensM\n" +
                "FQZvyAEAwW1oqgn9xvrlIeIuYB3OqvBOCOC542rHDdkF0e0OrwcBAMMxoPmcaH9Q\n" +
                "IkKHFZkDL24sT9vi7+/TS0MTfMTNhCwA\n" +
                "=DzWG\n" +
                "-----END PGP PUBLIC KEY BLOCK-----\n"
        private const val SIG_ED25519_B64 =
            "iJEEABYKADkWIQRw03hhg/3vfGP4TPfkSn9j8MMEyAUCaxW2cxsUgAAAAAAEAA5tYW51MiwyLjUrMS4xMiwyLDEACgkQ5Ep/Y/DDBMgAsgEA2tWpOjyt9I5jSW7GbdqBXB2HwM0anAWrl6dCSVrsEjcBAMY4sslwdcbIlF8v8+B4lbhKo4OHCNu87CBjnHIZs18F"
    }
}
