using System;
using System.Security.Cryptography;
using System.Text;

namespace SkyAudio
{
    /// <summary>Gemeinsame Schnittstelle der Verschlüsselungen: Header + PCM rein, fertiges Paket raus.</summary>
    public interface IPacketSealer : IDisposable
    {
        /// <summary>Verschlüsselt length Byte (Header + PCM) aus packet nach output; liefert die neue Länge.</summary>
        int Seal(byte[] packet, int length, byte[] output);
    }

    /// <summary>
    /// Verschlüsselt Audiopakete mit ChaCha20-Poly1305 (Format "SKYX", siehe docs/PROTOKOLL.md). Gleicher Aufbau
    /// wie SKYE (Header als AAD, Nonce 12, Chiffrat, Prüfsumme 16), aber ein anderes Verfahren und ein eigener
    /// Schlüssel. Der ESP32-S3 entschlüsselt es in Software rund 3× schneller als AES-GCM; erst damit reicht er für
    /// Hi-Res (96 kHz). Genommen wird es nur, wenn der Empfänger "chacha20" meldet und Windows es kann.
    /// </summary>
    public sealed class ChaChaSealer : IPacketSealer
    {
        public const uint MagicEncrypted = 0x58594B53; // "SKYX"
        private const string KeySalt = "SkyAudio-ChaCha-v1";
        private const int KeyIterations = 10000;
        private const int HeaderBytes = 20;
        private const int NonceBytes = AesGcmSealer.NonceBytes;
        private const int TagBytes = AesGcmSealer.TagBytes;

        private readonly ChaCha20Poly1305 _cipher;
        private readonly byte[] _nonce = new byte[NonceBytes];
        private uint _counter;

        /// <summary>Unterstützt Windows ChaCha20-Poly1305? (Windows 10 ab 2004/Windows 11, sonst AES-GCM.)</summary>
        public static bool IsSupported => ChaCha20Poly1305.IsSupported;

        public ChaChaSealer(string passphrase) : this(DeriveKey(passphrase), null) { }

        /// <summary>Direkt mit Schlüssel und (für Tests) fester Nonce; sonst Zufall.</summary>
        public ChaChaSealer(byte[] key, byte[] fixedNonce)
        {
            _cipher = new ChaCha20Poly1305(key);
            if (fixedNonce != null)
            {
                Array.Copy(fixedNonce, _nonce, NonceBytes);
                _counter = BitConverter.ToUInt32(fixedNonce, 8);
            }
            else
            {
                RandomNumberGenerator.Fill(_nonce.AsSpan(0, 8));  // Sitzungsteil der Nonce, neu bei jedem Start
            }
        }

        public static byte[] DeriveKey(string passphrase) =>
            Rfc2898DeriveBytes.Pbkdf2(Encoding.UTF8.GetBytes(passphrase), Encoding.UTF8.GetBytes(KeySalt), KeyIterations,
                                      HashAlgorithmName.SHA256, 32);

        public int Seal(byte[] packet, int length, byte[] output)
        {
            Array.Copy(packet, output, HeaderBytes);
            BitConverter.TryWriteBytes(output.AsSpan(0, 4), MagicEncrypted); // Kennung gehört zum geprüften Header

            BitConverter.TryWriteBytes(_nonce.AsSpan(8, 4), _counter);
            _counter++;
            if (_counter == 0) RandomNumberGenerator.Fill(_nonce.AsSpan(0, 8));
            Array.Copy(_nonce, 0, output, HeaderBytes, NonceBytes);

            int payload = length - HeaderBytes;
            int cipherAt = HeaderBytes + NonceBytes;
            _cipher.Encrypt(_nonce, packet.AsSpan(HeaderBytes, payload), output.AsSpan(cipherAt, payload),
                            output.AsSpan(cipherAt + payload, TagBytes), output.AsSpan(0, HeaderBytes));
            return cipherAt + payload + TagBytes;
        }

        public void Dispose() => _cipher.Dispose();
    }
}
