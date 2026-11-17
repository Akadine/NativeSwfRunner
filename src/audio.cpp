#include "audio.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace {
class BitReader {
public:
    explicit BitReader(const QByteArray &bytes)
        : data(reinterpret_cast<const uint8_t *>(bytes.constData())), bits(bytes.size() * 8) {}
    int remaining() const { return bits - position; }
    uint32_t get(unsigned count) {
        if (count > 24 || position + int(count) > bits)
            return 0;
        uint32_t value = 0;
        for (unsigned i = 0; i < count; ++i)
            value = (value << 1) | ((data[(position + int(i)) >> 3] >> (7 - ((position + int(i)) & 7))) & 1);
        position += int(count);
        return value;
    }
    int32_t signedBits(unsigned count) {
        const auto value = get(count);
        if (count == 0 || !(value & (uint32_t(1) << (count - 1))))
            return int32_t(value);
        return int32_t(value) - (int32_t(1) << count);
    }
private:
    const uint8_t *data = nullptr;
    int bits = 0;
    int position = 0;
};
constexpr std::array<int, 89> kAdpcmSteps = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
    73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
    449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
    2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
    7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
    24623,27086,29794,32767};
constexpr std::array<int, 16> kAdpcmIndex2 = {-1,2,-1,2,0,0,0,0,0,0,0,0,0,0,0,0};
constexpr std::array<int, 16> kAdpcmIndex3 = {-1,-1,1,2,-1,-1,1,2,0,0,0,0,0,0,0,0};
constexpr std::array<int, 16> kAdpcmIndex4 = {-1,-1,-1,-1,2,4,6,8,0,0,0,0,0,0,0,0};
constexpr std::array<int, 16> kAdpcmIndex5 = {-1,-1,-1,-1,-1,-1,-1,-1,1,2,4,6,8,10,13,16};
} // namespace

namespace nsr {

bool isPlayableSoundFormat(const QString &format) {
    return format == QStringLiteral("ADPCM") || format == QStringLiteral("MP3") ||
           format == QStringLiteral("PCM LE") ||
           format == QStringLiteral("WAV") || format == QStringLiteral("FLAC") ||
           format == QStringLiteral("MIDI") || format == QStringLiteral("Nellymoser 16k") ||
           format == QStringLiteral("Nellymoser 8k") || format == QStringLiteral("Speex");
}

QByteArray decodeSwfAdpcm(const Sound &sound) {
    if (sound.data.isEmpty() || sound.channels == 0 || sound.channels > 2)
        return {};
    BitReader reader(sound.data);
    if (reader.remaining() < 2)
        return {};
    const int bitsPerCode = int(reader.get(2)) + 2;
    const int signMask = 1 << (bitsPerCode - 1);
    const auto &indexTable = bitsPerCode == 2 ? kAdpcmIndex2
                              : bitsPerCode == 3 ? kAdpcmIndex3
                              : bitsPerCode == 4 ? kAdpcmIndex4 : kAdpcmIndex5;
    const int channels = sound.channels;
    QVector<int16_t> samples;
    const qsizetype expected = sound.samples ? qsizetype(sound.samples) * channels : -1;
    constexpr qsizetype maxSamples = 4 * 1024 * 1024;
    // SWF ADPCM stores a fresh predictor/index header every 4095 sample
    // frames. Resetting only at the beginning of the DefineSound payload
    // turns the next block header into audio codes and produces a loud,
    // high-frequency discontinuity on longer sounds.
    while (reader.remaining() >= 22 * channels &&
           (expected < 0 || samples.size() < expected) && samples.size() < maxSamples) {
        std::array<int, 2> predictor{};
        std::array<int, 2> stepIndex{};
        for (int channel = 0; channel < channels; ++channel) {
            predictor[channel] = std::clamp(reader.signedBits(16), -32768, 32767);
            stepIndex[channel] = std::clamp(int(reader.get(6)), 0, 88);
        }
        // Ruffle's decoder treats the predictor/index as decoder state, then
        // emits one decoded sample for each code. The header is repeated after
        // each 4095 codes; it is not itself an output sample.
        for (int frame = 0;
             frame < 4095 && reader.remaining() >= bitsPerCode * channels &&
             (expected < 0 || samples.size() < expected) && samples.size() < maxSamples;
             ++frame) {
            for (int channel = 0; channel < channels; ++channel) {
                const auto code = int(reader.get(unsigned(bitsPerCode)));
                auto step = kAdpcmSteps[stepIndex[channel]];
                int difference = 0;
                for (int mask = 1 << (bitsPerCode - 2); mask; mask >>= 1) {
                    if (code & mask)
                        difference += step;
                    step >>= 1;
                }
                difference += step;
                predictor[channel] += (code & signMask) ? -difference : difference;
                predictor[channel] = std::clamp(predictor[channel], -32768, 32767);
                stepIndex[channel] = std::clamp(stepIndex[channel] + indexTable[code & (signMask - 1)], 0, 88);
                samples.push_back(int16_t(predictor[channel]));
                if (expected >= 0 && samples.size() >= expected)
                    break;
            }
        }
    }
    // Ruffle consumes valid ADPCM data until the bitstream ends even when the
    // declared sample count is a few samples larger than the encoded payload.
    if (samples.isEmpty())
        return {};
    QByteArray pcm;
    pcm.resize(samples.size() * 2);
    for (qsizetype i = 0; i < samples.size(); ++i) {
        const auto sample = uint16_t(samples[i]);
        pcm[2 * i] = char(sample & 0xff);
        pcm[2 * i + 1] = char(sample >> 8);
    }
    return pcm;
}

QByteArray audioPayload(const Sound &sound) {
    if (sound.format == QStringLiteral("PCM LE"))
        return makePcmWave(sound);
    if (sound.format == QStringLiteral("ADPCM")) {
        auto decoded = sound;
        decoded.bits = 16;
        decoded.data = decodeSwfAdpcm(sound);
        decoded.format = QStringLiteral("PCM LE");
        return makePcmWave(decoded);
    }
    if (sound.format == QStringLiteral("MP3") || sound.format == QStringLiteral("WAV") ||
        sound.format == QStringLiteral("FLAC") || sound.format == QStringLiteral("MIDI"))
        return sound.data;
    if (sound.format == QStringLiteral("Nellymoser 16k") ||
        sound.format == QStringLiteral("Nellymoser 8k") || sound.format == QStringLiteral("Speex"))
        return sound.data;
    return {};
}

QByteArray makePcmWave(const Sound &sound) {
    if ((sound.bits != 8 && sound.bits != 16) || sound.channels == 0 || sound.channels > 8 ||
        sound.rate <= 0. || sound.data.isEmpty())
        return {};
    auto put16 = [](QByteArray &out, uint16_t value) {
        out.append(char(value & 255));
        out.append(char(value >> 8));
    };
    auto put32 = [](QByteArray &out, uint32_t value) {
        for (int i = 0; i < 4; ++i)
            out.append(char(value >> (8 * i)));
    };
    const auto bytesPerSample = uint32_t(sound.bits / 8);
    const auto blockAlign = uint32_t(sound.channels) * bytesPerSample;
    const auto rate = uint32_t(std::clamp(sound.rate, 1., 192000.));
    const auto dataSize = uint32_t(sound.data.size());
    QByteArray wav("RIFF", 4);
    put32(wav, 36 + dataSize);
    wav.append("WAVEfmt ", 8);
    put32(wav, 16);
    put16(wav, 1);
    put16(wav, sound.channels);
    put32(wav, rate);
    put32(wav, rate * blockAlign);
    put16(wav, uint16_t(blockAlign));
    put16(wav, sound.bits);
    wav.append("data", 4);
    put32(wav, dataSize);
    wav.append(sound.data);
    return wav;
}

} // namespace nsr
