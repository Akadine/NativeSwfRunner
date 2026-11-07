#pragma once

#include "movie.h"

namespace nsr {

// Wrap an embedded SWF PCM payload in a canonical RIFF/WAVE container for
// platform audio backends. Invalid metadata returns an empty payload.
QByteArray makePcmWave(const Sound &sound);
QByteArray decodeSwfAdpcm(const Sound &sound);
bool isPlayableSoundFormat(const QString &format);
QByteArray audioPayload(const Sound &sound);

} // namespace nsr
