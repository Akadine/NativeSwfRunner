#pragma once

#include "avm2.h"
#include "movie.h"

#include <QAudioSink>
#include <QByteArray>
#include <QHash>
#include <QIODevice>
#include <QMutex>
#include <QSet>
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
    /** Returns the selected sample format and channel layout for PCM output. */
    QAudioFormat outputFormat() const;
    bool supports(const Sound &sound) const;
    void start(const SoundEvent &event, const Sound &sound, int voiceId = -1);
    bool startCached(const SoundEvent &event, int voiceId);
    bool cacheDecoded(int voiceId, QVector<int16_t> pcm, int rate, int channels);
    void forgetSource(int voiceId);
    void startDecoded(const SoundEvent &event, int voiceId, QVector<int16_t> pcm,
                      int rate, int channels);
    void stop(int voiceId);
    void stopAll();
    void transform(int voiceId, double volume, double pan);
    void setPlaybackRate(double rate);

  private:
    struct Source;
    struct Voice;
    class Device;
    friend class Device;

    qint64 render(char *output, qint64 bytes);
    std::shared_ptr<const Source> sourceFor(int voiceId, const Sound &sound);
    void queueVoice(const SoundEvent &event, int voiceId,
                    std::shared_ptr<const Source> source);

    QAudioFormat format;
    QAudioSink *sink = nullptr;
    Device *device = nullptr;
    mutable QMutex mutex;
    std::vector<Voice> voices;
    QHash<int, std::shared_ptr<const Source>> sources;
    double playbackRate = 1.;
    double limiterGain = 1.;
    bool limiterTraceLogged = false;
    quint64 nextVoiceTraceId = 1;
    QSet<quint64> firstVoiceBlockTraceLogged;
    QSet<quint64> firstNonzeroVoiceTraceLogged;
};

} // namespace nsr
