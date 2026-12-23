"""AUTH1/AUTH2 vectors from a Roast-Tech session on SR900 firmware v02.06.06."""

from __future__ import annotations

import hashlib
import hmac
import unittest

PSK = bytes.fromhex("9835e9754e420ab678bbb49172d236f78ef7d7ba1ac8c6ea16e0a41856d1cee3")
CA_X = bytes.fromhex("b30d2b46a977691b8d0a9ce399b9f834d8217b4b4b17f506874abaab42984997")
CA_Y = bytes.fromhex("f3516e39820ea0302766c2df1dd18801599597235b3fdd2ebc12cd17e437e79d")

AUTH1 = bytes.fromhex(
    "01d065db6b1dd90563fe68284e31ce586b67d23ab533138e464842de90801d61d72597ba644152a91c"
    "e1964de5905376cb04ef1a882dd66bd22a5922fc2d007926fae3b24ed9ca5e7b27ff493d69cb7ddf81"
    "3399de3443982d6179ecf83bdb4131718675ba96306da502879d8117c60c2f6326d4d4047005487890"
    "2a90ed9e14d9"
)
AUTH2 = bytes.fromhex(
    "017e1fb34b5924f50d8b6b7b4227e3ead1a83de38a4604e5d90cf45799a71d8d30f4f1ad2b87146282"
    "c5119f493e07a2f38b8b1b8cb843b4bb020f8996bc0dc1b4151b845439669531ce205d52fa9800a142"
    "2a88b66f4d4185e78b9bef8ec8f88d0a07362508383ed9cf0fc129abbee38752544331010100007e1f"
    "b34b5924f50d8b6b7b4227e3ead1d2485679c1ab403378ffa46cf7fa6d29abd4b8be2d68beef4d6ce7"
    "90a95b7ff761865972040f8856e4483c82ccb195359c14d1140b89445a19db0c9c87594b1617e27d06"
    "0b7f4dabc686a4cd4fa81dd5fc3ab7b36780395e8cbdd89b15c87e892b08b3e7132ca813ad87f30f76"
    "009e7146a2feb16c40873ad0c962c93c63a09e8b00380febd7dcd66d7190179eb06c75fed819971aca"
    "e37147374238d353f0229c8ed7294a8dc81cbdd2bfb2f0d73b3dbe46d6e0aa54324f5d7d5e4392dad7"
    "1b887b442ca7dd1cc0eaa58c54867de31d34d1577e2c520a74c75c62ff6569adc3"
)


class Sr900CryptoTests(unittest.TestCase):
    def test_auth1_length_and_hmac(self) -> None:
        self.assertEqual(len(AUTH1), 129)
        self.assertEqual(AUTH1[0], 0x01)
        expect = hmac.new(PSK, b"SR900-AUTH1" + AUTH1[:97], hashlib.sha256).digest()
        self.assertEqual(AUTH1[97:], expect)

    def test_auth2_layout_and_hmac(self) -> None:
        self.assertEqual(len(AUTH2), 361)
        self.assertEqual(AUTH2[0], 0x01)
        self.assertEqual(AUTH2[0x71:0x75], b"RTC1")
        self.assertEqual(AUTH2[0x75:0x79], bytes([0x01, 0x01, 0x00, 0x00]))
        self.assertEqual(AUTH2[0x01:0x11], AUTH2[0x79:0x89])
        msg = (
            b"SR900-AUTH2"
            + bytes([0x01])
            + AUTH1[1:33]
            + AUTH1[33:65]
            + AUTH1[65:97]
            + AUTH2[0x01:0x109]
        )
        expect = hmac.new(PSK, msg, hashlib.sha256).digest()
        self.assertEqual(AUTH2[0x109:0x129], expect)

    def test_auth2_signatures(self) -> None:
        try:
            from cryptography.exceptions import InvalidSignature
            from cryptography.hazmat.primitives import hashes
            from cryptography.hazmat.primitives.asymmetric import ec
            from cryptography.hazmat.primitives.asymmetric.utils import (
                Prehashed,
                encode_dss_signature,
            )
        except ImportError:
            self.skipTest("cryptography is not installed")

        def verify(x: bytes, y: bytes, digest: bytes, sig: bytes) -> None:
            pub = ec.EllipticCurvePublicNumbers(
                int.from_bytes(x, "big"), int.from_bytes(y, "big"), ec.SECP256R1()
            ).public_key()
            der = encode_dss_signature(
                int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big")
            )
            try:
                pub.verify(der, digest, ec.ECDSA(Prehashed(hashes.SHA256())))
            except InvalidSignature:
                self.fail("ECDSA signature did not verify")

        cert = AUTH2[0x71:0xC9]
        verify(CA_X, CA_Y, hashlib.sha256(cert).digest(), AUTH2[0xC9:0x109])
        sig2 = (
            b"SR900-SIG2"
            + bytes([0x01])
            + AUTH1[1:33]
            + AUTH1[33:65]
            + AUTH1[65:97]
            + AUTH2[0x01:0x129]
        )
        verify(cert[0x18:0x38], cert[0x38:0x58], hashlib.sha256(sig2).digest(), AUTH2[0x129:0x169])


if __name__ == "__main__":
    unittest.main()
