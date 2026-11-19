using System;
using NAudio.Dsp;
using NAudio.Wave;

namespace SkyAudio
{
    /// <summary>
    /// Wandelt das, was Windows liefert (meist 32-Bit-Float, 44,1 bis 192 kHz, 2 bis 8 Kanäle),
    /// in das Protokollformat: 16 Bit Stereo mit 44,1 oder 48 kHz.
    /// </summary>
    public sealed class AudioConverter
    {
        // Kennung für Gleitkomma in WAVEFORMATEXTENSIBLE. WASAPI meldet sein Format fast immer in dieser Form.
        private static readonly Guid IeeeFloatSubtype = new Guid("00000003-0000-0010-8000-00aa00389b71");
        private const float CenterGain = 0.707f;   // -3 dB: üblicher Faktor für Mitte/Surround im Stereo-Downmix

        private readonly WaveFormat _input;
        private readonly int _channels;
        private readonly bool _isFloat;
        private readonly WdlResampler _resampler;
        private float[] _stereo = new float[0];

        /// <summary>Abtastrate, die beim Empfänger ankommt.</summary>
        public int OutputRate { get; }

        /// <param name="maxRate">Höchste Rate laut Empfänger (dynamische Rate, SKYF maxRate); 0 = keine Grenze.
        /// Liegt die Rate darüber, rechnet die App auf 44,1/48 kHz herunter.</param>
        public AudioConverter(WaveFormat input, int maxRate = 0)
        {
            _input = input;
            _channels = input.Channels;
            _isFloat = input.Encoding == WaveFormatEncoding.IeeeFloat ||
                       (input is WaveFormatExtensible extensible && extensible.SubFormat == IeeeFloatSubtype);

            // Hi-Res: 88,2 und 96 kHz gehen unverändert hinaus (Empfänger ab Firmware mit "maxRate" 96000).
            // Höhere Raten (176,4/192 kHz) rechnet die App auf 88,2/96 kHz herunter, niedrigere auf 44,1/48 kHz.
            int rate = input.SampleRate;
            bool nativeRate = rate == 44100 || rate == 48000 || rate == 88200 || rate == 96000;
            // Vielfache von 44,1 kHz bleiben in ihrer Familie, das ist für die Umrechnung am gutmütigsten.
            bool family441 = rate % 44100 == 0 || rate % 11025 == 0;
            OutputRate = nativeRate ? rate : rate > 96000 ? (family441 ? 88200 : 96000) : (family441 ? 44100 : 48000);
            if (maxRate > 0 && OutputRate > maxRate) OutputRate = family441 ? 44100 : 48000;
            nativeRate = OutputRate == rate;
            if (!nativeRate)
            {
                _resampler = new WdlResampler();
                _resampler.SetMode(true, 2, false);
                _resampler.SetFilterParms();
                _resampler.SetFeedMode(true);
                _resampler.SetRates(input.SampleRate, OutputRate);
            }
        }

        /// <summary>
        /// Wandelt einen Block in Float-Stereo (verschachtelt) mit voller Auflösung um und liefert die Anzahl Samples.
        /// Diese Fassung nutzt der Sender; die Bittiefe für das Netz wählt er erst je Paket.
        /// </summary>
        public int ConvertFloat(byte[] data, int count, ref float[] output)
        {
            int frames = ToStereo(data, count, out float[] source);
            if (output == null || output.Length < frames * 2) output = new float[frames * 2];
            Array.Copy(source, output, frames * 2);
            return frames * 2;
        }

        // Gemeinsamer Teil: in Stereo-Float wandeln und bei Bedarf umtakten. Liefert die Anzahl Frames.
        private int ToStereo(byte[] data, int count, out float[] source)
        {
            int frames = count / _input.BlockAlign;
            if (_stereo.Length < frames * 2) _stereo = new float[frames * 2];
            for (int frame = 0; frame < frames; frame++)
            {
                ReadFrame(data, frame * _input.BlockAlign, out _stereo[frame * 2], out _stereo[frame * 2 + 1]);
            }

            source = _stereo;
            int outFrames = frames;
            if (_resampler != null)
            {
                int inNeeded = _resampler.ResamplePrepare(frames, 2, out float[] inBuffer, out int inOffset);
                Array.Copy(_stereo, 0, inBuffer, inOffset, Math.Min(frames, inNeeded) * 2);
                int capacity = (int)((long)frames * OutputRate / _input.SampleRate) + 32;
                if (_resampled.Length < capacity * 2) _resampled = new float[capacity * 2];
                outFrames = _resampler.ResampleOut(_resampled, 0, Math.Min(frames, inNeeded), capacity, 2);
                source = _resampled;
            }

            return outFrames;
        }

        /// <summary>Wandelt einen Block in 16-Bit-Stereo um und liefert die Anzahl Bytes (für die Prüfung).</summary>
        public int Convert(byte[] data, int count, ref byte[] output)
        {
            int outFrames = ToStereo(data, count, out float[] source);
            const int sourceOffset = 0;
            int bytes = outFrames * 4;
            if (output == null || output.Length < bytes) output = new byte[bytes];
            for (int i = 0; i < outFrames * 2; i++)
            {
                float sample = source[sourceOffset + i];
                if (sample > 1f) sample = 1f;
                else if (sample < -1f) sample = -1f;
                short value = (short)(sample * 32767f);
                output[i * 2] = (byte)value;
                output[i * 2 + 1] = (byte)(value >> 8);
            }
            return bytes;
        }

        private float[] _resampled = new float[0];

        private void ReadFrame(byte[] data, int offset, out float left, out float right)
        {
            int sampleBytes = _input.BitsPerSample / 8;
            float Channel(int index) => ReadSample(data, offset + index * sampleBytes);

            if (_channels == 1)
            {
                left = right = Channel(0);
            }
            else if (_channels == 2)
            {
                left = Channel(0);
                right = Channel(1);
            }
            else
            {
                // Mehrkanal: Windows-Reihenfolge FL FR FC LFE BL BR SL SR. LFE entfällt im Downmix bewusst.
                left = Channel(0);
                right = Channel(1);
                if (_channels >= 3)
                {
                    float center = Channel(2) * CenterGain;
                    left += center;
                    right += center;
                }
                for (int surround = 4; surround + 1 < _channels; surround += 2)
                {
                    left += Channel(surround) * CenterGain;
                    right += Channel(surround + 1) * CenterGain;
                }
                // Summe kann übersteuern; pauschal absenken ist hier besser als Begrenzen.
                left *= 0.5f;
                right *= 0.5f;
            }
        }

        private float ReadSample(byte[] data, int offset)
        {
            switch (_input.BitsPerSample)
            {
                case 32 when _isFloat:
                    return BitConverter.ToSingle(data, offset);
                case 32:
                    return BitConverter.ToInt32(data, offset) / 2147483648f;
                case 24:
                    return ((data[offset + 2] << 24) | (data[offset + 1] << 16) | (data[offset] << 8)) / 2147483648f;
                case 16:
                    return BitConverter.ToInt16(data, offset) / 32768f;
                default:
                    return 0f;
            }
        }
    }
}
