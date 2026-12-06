package org.rouyashiki.yukisu.update

import org.bouncycastle.asn1.sec.SECObjectIdentifiers
import org.bouncycastle.bcpg.ECDSAPublicBCPGKey
import org.bouncycastle.bcpg.HashAlgorithmTags
import org.bouncycastle.bcpg.PublicKeyAlgorithmTags
import org.bouncycastle.crypto.digests.SHA512Digest
import org.bouncycastle.crypto.params.ECDomainParameters
import org.bouncycastle.crypto.params.ECPublicKeyParameters
import org.bouncycastle.crypto.signers.DSADigestSigner
import org.bouncycastle.crypto.signers.ECDSASigner
import org.bouncycastle.crypto.signers.StandardDSAEncoding
import org.bouncycastle.math.ec.custom.sec.SecP521R1Curve
import org.bouncycastle.openpgp.PGPException
import org.bouncycastle.openpgp.PGPPublicKey
import org.bouncycastle.openpgp.operator.PGPContentVerifier
import org.bouncycastle.openpgp.operator.PGPContentVerifierBuilder
import org.bouncycastle.openpgp.operator.PGPContentVerifierBuilderProvider
import org.bouncycastle.util.BigIntegers
import org.bouncycastle.util.encoders.Hex
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ksuApp
import java.io.OutputStream

/** Verifies only the OpenPGP NIST P-521 ECDSA + SHA-512 pair used by the pinned CI key. */
internal object NistP521PgpContentVerifierProvider : PGPContentVerifierBuilderProvider {
    private const val UNCOMPRESSED_POINT_BYTES = 1 + 66 + 66
    private const val UNCOMPRESSED_POINT_TAG: Byte = 0x04

    private val CURVE = SecP521R1Curve()
    private val DOMAIN_PARAMS = ECDomainParameters(
        CURVE,
        CURVE.decodePoint(
            Hex.decodeStrict(
                "04" +
                    "00C6858E06B70404E9CD9E3ECB662395B4429C648139053FB521F828AF606B4" +
                    "D3DBAA14B5E77EFE75928FE1DC127A2FFA8DE3348B3C1856A429BF97E7E31C2E5BD66" +
                    "011839296A789A3BC0045C8A5FB42C7D1BD998F54449579B446817AFBD17273E" +
                    "662C97EE72995EF42640C550B9013FAD0761353C7086A272C24088BE94769FD16650"
            )
        ),
        CURVE.order,
        CURVE.cofactor,
    )

    override fun get(keyAlgorithm: Int, hashAlgorithm: Int): PGPContentVerifierBuilder {
        if (keyAlgorithm != PublicKeyAlgorithmTags.ECDSA) {
            throw invalidSignature()
        }
        if (hashAlgorithm != HashAlgorithmTags.SHA512) {
            throw invalidSignature()
        }
        return PGPContentVerifierBuilder(::buildVerifier)
    }

    private fun buildVerifier(publicKey: PGPPublicKey): PGPContentVerifier {
        if (publicKey.algorithm != PublicKeyAlgorithmTags.ECDSA) {
            throw invalidSignature()
        }
        val key = publicKey.publicKeyPacket.key as? ECDSAPublicBCPGKey
            ?: throw invalidSignature()
        if (key.curveOID != SECObjectIdentifiers.secp521r1) {
            throw invalidSignature()
        }

        val encodedPoint = BigIntegers.asUnsignedByteArray(key.encodedPoint)
        if (encodedPoint.size != UNCOMPRESSED_POINT_BYTES || encodedPoint[0] != UNCOMPRESSED_POINT_TAG) {
            throw invalidSignature()
        }
        val publicKeyParams = try {
            ECPublicKeyParameters(CURVE.decodePoint(encodedPoint), DOMAIN_PARAMS)
        } catch (error: RuntimeException) {
            throw PGPException(invalidSignatureMessage(), error)
        }
        return NistP521PgpContentVerifier(
            publicKey.keyID,
            publicKeyParams,
        )
    }

    private fun invalidSignature(): PGPException = PGPException(invalidSignatureMessage())

    private fun invalidSignatureMessage(): String =
        runCatching { ksuApp.getString(R.string.ci_update_error_signature_invalid) }
            .getOrDefault("Invalid CI update signature")
}

private class NistP521PgpContentVerifier(
    private val keyId: Long,
    publicKey: ECPublicKeyParameters,
) : PGPContentVerifier {
    private val signer = DSADigestSigner(
        ECDSASigner(),
        SHA512Digest(),
        StandardDSAEncoding.INSTANCE,
    ).apply {
        init(false, publicKey)
    }
    private val output = object : OutputStream() {
        override fun write(value: Int) = signer.update(value.toByte())

        override fun write(buffer: ByteArray, offset: Int, length: Int) =
            signer.update(buffer, offset, length)
    }

    override fun getOutputStream(): OutputStream = output

    override fun getHashAlgorithm(): Int = HashAlgorithmTags.SHA512

    override fun getKeyAlgorithm(): Int = PublicKeyAlgorithmTags.ECDSA

    override fun getKeyID(): Long = keyId

    override fun verify(expected: ByteArray): Boolean = signer.verifySignature(expected)
}
