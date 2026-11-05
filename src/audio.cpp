#include "audio.h"

#include <algorithm>

namespace nsr {

bool isPlayableSoundFormat(const QString &format) {
    return format == QStringLiteral("MP3") || format == QStringLiteral("PCM LE") ||
           format == QStringLiteral("WAV") || format == QStringLiteral("FLAC") ||
           format == QStringLiteral("MIDI");
}

QByteArray audioPayload(const Sound &sound) {
    if (sound.format == QStringLiteral("PCM LE"))
        return makePcmWave(sound);
    if (sound.format == QStringLiteral("MP3") || sound.format == QStringLiteral("WAV") ||
        sound.format == QStringLiteral("FLAC") || sound.format == QStringLiteral("MIDI"))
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
