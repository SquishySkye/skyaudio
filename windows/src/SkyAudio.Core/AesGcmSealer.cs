using System;
using System.Security.Cryptography;
using System.Text;

namespace SkyAudio
{
    /// <summary>
    /// Verschlüsselt Audiopakete mit AES-256-GCM (Format "SKYE", siehe docs/PROTOKOLL.md).
    ///
    /// .NET Framework 4.8 hat kein AesGcm. Deshalb steht GCM hier selbst nach NIST SP 800-38D: der AES-Block
    /// kommt aus System.Security.Cryptography (ECB auf einzelne Zählerblöcke = CTR-Modus), die Prüfsumme
    /// (GHASH) ist eine einfache Multiplikation im Körper GF(2^128). Geprüft wird das gegen den NIST-Testvektor
    /// (Program --test-gcm) und Ende-zu-Ende gegen OpenSSL im Simulator.
    /// </summary>
    public sealed class AesGcmSealer : IPacketSealer
    {
        public const uint MagicEncrypted = 0x45594B53; // "SKYE"
        public const int NonceBytes = 12;
        public const int TagBytes = 16;
        public const int Overhead = NonceBytes + TagBytes;
        private const string KeySalt = "SkyAudio-Schluessel-v1";
        private const int KeyIterations = 10000;
        private const int HeaderBytes = 20;

        private readonly Aes _aes;
        private readonly ICryptoTransform _block;   // AES-Verschlüsselung eines 16-Byte-Blocks
        private readonly ulong _hHigh, _hLow;       // GHASH-Schlüssel H = AES(0)
        private readonly byte[] _nonce = new byte[NonceBytes];
        private uint _counter;
        private readonly byte[] _counterBlock = new byte[16];
        private readonly byte[] _keyStream = new byte[16];

        /// <summary>Leitet den Schlüssel aus dem Passwort ab: PBKDF2-HMAC-SHA256, wie Firmware und andere Sender.</summary>
        public AesGcmSealer(string passphrase) : this(DeriveKey(passphrase), null) { }

        /// <summary>Direkt mit Schlüssel und (für Tests) fester Nonce; sonst Zufall.</summary>
        public AesGcmSealer(byte[] key, byte[] fixedNonce)
        {
            _aes = Aes.Create();
            _aes.Mode = CipherMode.ECB;
            _aes.Padding = PaddingMode.None;
            _aes.Key = key;
            _block = _aes.CreateEncryptor();

            var h = new byte[16];
            _block.TransformBlock(new byte[16], 0, 16, h, 0);
            _hHigh = ReadBigEndian(h, 0);
            _hLow = ReadBigEndian(h, 8);

            if (fixedNonce != null)
            {
                Array.Copy(fixedNonce, _nonce, NonceBytes);
                _counter = (uint)(fixedNonce[8] | fixedNonce[9] << 8 | fixedNonce[10] << 16 | fixedNonce[11] << 24);
            }
            else
            {
                using (var random = RandomNumberGenerator.Create()) random.GetBytes(_nonce, 0, 8);
            }
        }

        public static byte[] DeriveKey(string passphrase)
        {
            using (var kdf = new Rfc2898DeriveBytes(Encoding.UTF8.GetBytes(passphrase), Encoding.UTF8.GetBytes(KeySalt),
                                                    KeyIterations, HashAlgorithmName.SHA256))
            {
                return kdf.GetBytes(32);
            }
        }

        /// <summary>Verschlüsselt length Byte (Header + PCM) aus packet nach output; liefert die neue Länge.</summary>
        public int Seal(byte[] packet, int length, byte[] output)
        {
            Array.Copy(packet, output, HeaderBytes);
            WriteLittleEndian(output, 0, MagicEncrypted); // Kennung gehört zum geprüften Header

            WriteLittleEndian(_nonce, 8, _counter);
            _counter++;
            if (_counter == 0) using (var random = RandomNumberGenerator.Create()) random.GetBytes(_nonce, 0, 8);
            Array.Copy(_nonce, 0, output, HeaderBytes, NonceBytes);

            int payload = length - HeaderBytes;
            int cipherAt = HeaderBytes + NonceBytes;
            Encrypt(_nonce, packet, HeaderBytes, payload, output, cipherAt, output, 0, HeaderBytes, output, cipherAt + payload);
            return cipherAt + payload + TagBytes;
        }

        /// <summary>GCM mit 96-Bit-IV: CTR-Verschlüsselung ab Zähler 2, Prüfsumme mit Zähler 1.</summary>
        internal void Encrypt(byte[] iv, byte[] plain, int plainAt, int plainLength, byte[] cipher, int cipherAt,
                              byte[] aad, int aadAt, int aadLength, byte[] tag, int tagAt)
        {
            Array.Copy(iv, _counterBlock, NonceBytes);
            for (int i = 0; i < plainLength; i += 16)
            {
                SetCounter(2 + (uint)(i / 16));
                _block.TransformBlock(_counterBlock, 0, 16, _keyStream, 0);
                int n = Math.Min(16, plainLength - i);
                for (int k = 0; k < n; k++) cipher[cipherAt + i + k] = (byte)(plain[plainAt + i + k] ^ _keyStream[k]);
            }

            ulong xHigh = 0, xLow = 0;
            Absorb(aad, aadAt, aadLength, ref xHigh, ref xLow);
            Absorb(cipher, cipherAt, plainLength, ref xHigh, ref xLow);
            xHigh ^= (ulong)aadLength * 8;      // Längenblock: Bits von AAD und Chiffrat, je 64 Bit Big Endian
            xLow ^= (ulong)plainLength * 8;
            Multiply(ref xHigh, ref xLow);

            SetCounter(1);
            _block.TransformBlock(_counterBlock, 0, 16, _keyStream, 0);
            for (int k = 0; k < 8; k++)
            {
                tag[tagAt + k] = (byte)(_keyStream[k] ^ (byte)(xHigh >> (56 - 8 * k)));
                tag[tagAt + 8 + k] = (byte)(_keyStream[8 + k] ^ (byte)(xLow >> (56 - 8 * k)));
            }
        }

        private void SetCounter(uint value)
        {
            _counterBlock[12] = (byte)(value >> 24);
            _counterBlock[13] = (byte)(value >> 16);
            _counterBlock[14] = (byte)(value >> 8);
            _counterBlock[15] = (byte)value;
        }

        // GHASH über data, aufgefüllt auf ganze 16-Byte-Blöcke.
        private void Absorb(byte[] data, int at, int length, ref ulong xHigh, ref ulong xLow)
        {
            var block = new byte[16];
            for (int i = 0; i < length; i += 16)
            {
                int n = Math.Min(16, length - i);
                Array.Clear(block, 0, 16);
                Array.Copy(data, at + i, block, 0, n);
                xHigh ^= ReadBigEndian(block, 0);
                xLow ^= ReadBigEndian(block, 8);
                Multiply(ref xHigh, ref xLow);
            }
        }

        // X = X · H in GF(2^128), Bitfolge wie in SP 800-38D (Algorithmus 1): höchstes Bit zuerst.
        private void Multiply(ref ulong xHigh, ref ulong xLow)
        {
            ulong zHigh = 0, zLow = 0, vHigh = _hHigh, vLow = _hLow;
            for (int i = 0; i < 128; i++)
            {
                ulong bit = i < 64 ? (xHigh >> (63 - i)) & 1 : (xLow >> (127 - i)) & 1;
                if (bit != 0) { zHigh ^= vHigh; zLow ^= vLow; }
                bool carry = (vLow & 1) != 0;
                vLow = (vLow >> 1) | (vHigh << 63);
                vHigh >>= 1;
                if (carry) vHigh ^= 0xE100000000000000UL;
            }
            xHigh = zHigh;
            xLow = zLow;
        }

        private static ulong ReadBigEndian(byte[] data, int at)
        {
            ulong value = 0;
            for (int i = 0; i < 8; i++) value = (value << 8) | data[at + i];
            return value;
        }

        private static void WriteLittleEndian(byte[] buffer, int at, uint value)
        {
            buffer[at] = (byte)value;
            buffer[at + 1] = (byte)(value >> 8);
            buffer[at + 2] = (byte)(value >> 16);
            buffer[at + 3] = (byte)(value >> 24);
        }

        public void Dispose()
        {
            _block.Dispose();
            _aes.Dispose();
        }
    }
}
