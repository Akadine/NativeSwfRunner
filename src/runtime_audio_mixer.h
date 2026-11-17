#pragma once

#include "avm2.h"
#include "movie.h"

#include <QAudioSink>
#include <QByteArray>
#include <QHash>
#include <QIODevice>
#include <QMutex>
#include <QVector>
#include <memory>
#include <vector>

namespace nsr {

// Shared PCM output for SWF event sounds. The mixer owns looping, envelopes,
// and channel pan so those controls do not depend on one QMediaPlayer per cue.
class RuntimeAudioMixer final : public QObject {
  public:
    explicit RuntimeAudioMixer(QObject *parent = nullptr);
    ~RuntimeAudioMixer() override;

    bool available() const;
    bool supports(const Sound &sound) const;
    void start(const SoundEvent &event, const Sound &sound);
    void stop(uint16_t assetId);
    void stopAll();
    void transform(uint16_t assetId, double volume, double pan);
    void setPlaybackRate(double rate);

  private:
    struct Source;
    struct Voice;
    class Device;
    friend class Device;

    qint64 render(char *output, qint64 bytes);
    std::shared_ptr<const Source> sourceFor(uint16_t assetId, const Sound &sound);

    QAudioFormat format;
    QAudioSink *sink = nullptr;
    Device *device = nullptr;
    mutable QMutex mutex;
    std::vector<Voice> voices;
    QHash<int, std::shared_ptr<const Source>> sources;
    double playbackRate = 1.;
    double limiterGain = 1.;
    bool limiterTraceLogged = false;
};

} // namespace nsr
