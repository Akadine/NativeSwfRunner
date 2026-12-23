#include "runtime_audio_mixer.h"

#include "audio.h"
#include "logger.h"

#include <QAudioDevice>
#include <QMediaDevices>
#include <QMutexLocker>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace nsr {

struct RuntimeAudioMixer::Source {
    QVector<int16_t> pcm;
    int channels = 1;
    int rate = 0;
    qint64 frames = 0;
};

struct RuntimeAudioMixer::Voice {
    int voiceId = 0;
    quint64 traceId = 0;
    qint64 traceFrames = 0;
    double tracePeak = 0.;
    std::shared_ptr<const Source> source;
    qint64 inFrame = 0;
    qint64 outFrame = 0;
    qint64 loopsLeft = 1;
    qint64 loopsPlayed = 0;
    double cursor = 0.;
    double volume = 1.;
    double pan = 0.;
    QVector<uint32_t> envelopePositions44;
    QVector<uint16_t> envelopeLeftLevels;
    QVector<uint16_t> envelopeRightLevels;
    bool active = true;
};

class RuntimeAudioMixer::Device final : public QIODevice {
  public:
    explicit Device(RuntimeAudioMixer *mixer) : QIODevice(mixer), mixer(mixer) {
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }

  protected:
    qint64 bytesAvailable() const override {
        return QIODevice::bytesAvailable() + 16384;
    }
    bool isSequential() const override { return true; }
    qint64 readData(char *data, qint64 maxSize) override {
        return mixer ? mixer->render(data, maxSize) : 0;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

  private:
    RuntimeAudioMixer *mixer = nullptr;
};

RuntimeAudioMixer::RuntimeAudioMixer(QObject *parent) : QObject(parent) {
    format.setSampleRate(44100);
    // Channel count alone leaves the layout unknown; PipeWire then exposes
    // the output as AUX channels instead of routing it to front-left/right.
    format.setChannelConfig(QAudioFormat::ChannelConfigStereo);
    // Ruffle keeps the mix in float through the output callback. Prefer the
    // same path so overlapping voices do not get quantized/clipped to int16
    // before the system audio backend receives them.
    format.setSampleFormat(QAudioFormat::Float);
    const auto outputDevice = QMediaDevices::defaultAudioOutput();
    if (outputDevice.isNull()) {
        Logger::global().scoped("audio.mixer").warn(
            "no default audio output device");
        return;
    }
    if (!outputDevice.isFormatSupported(format)) {
        format.setSampleFormat(QAudioFormat::Int16);
        if (!outputDevice.isFormatSupported(format)) {
            Logger::global().scoped("audio.mixer").warn(
                "default output supports neither 44100 Hz stereo float nor signed 16-bit PCM");
            return;
        }
        Logger::global().scoped("audio.mixer").warn(
            "float32 output unavailable; using signed 16-bit PCM with peak limiting");
    }
    device = new Device(this);
    sink = new QAudioSink(outputDevice, format, this);
    sink->setBufferSize(8192);
    QObject::connect(sink, &QAudioSink::stateChanged, this,
                     [this](QtAudio::State state) {
        if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO")) {
            const char *stateName = "unknown";
            switch (state) {
            case QtAudio::ActiveState:
                stateName = "active";
                break;
            case QtAudio::SuspendedState:
                stateName = "suspended";
                break;
            case QtAudio::StoppedState:
                stateName = "stopped";
                break;
            case QtAudio::IdleState:
                stateName = "idle";
                break;
            }
            Logger::global().scoped("audio.mixer").debug(
                "sink state=" + std::string(stateName) + " error=" +
                std::to_string(int(sink ? sink->error() : QtAudio::NoError)));
        }
    });
    sink->start(device);
    if (sink->error() != QtAudio::NoError) {
        Logger::global().scoped("audio.mixer").warn(
            "failed to start shared PCM output; Qt audio error=" +
            std::to_string(int(sink->error())));
        sink->stop();
        sink = nullptr;
    } else {
        Logger::global().scoped("audio.mixer").info(
            "shared PCM output started device=" + outputDevice.description().toStdString() +
            " format=44100Hz-stereo-" +
            (format.sampleFormat() == QAudioFormat::Float ? std::string("float32")
                                                           : std::string("int16")));
    }
}

RuntimeAudioMixer::~RuntimeAudioMixer() {
    if (sink)
        sink->stop();
}

bool RuntimeAudioMixer::available() const { return sink != nullptr; }

QAudioFormat RuntimeAudioMixer::outputFormat() const { return format; }

bool RuntimeAudioMixer::supports(const Sound &sound) const {
    return available() &&
           (sound.format == QStringLiteral("ADPCM") ||
            sound.format == QStringLiteral("PCM LE")) &&
           sound.rate > 0. && sound.channels >= 1 && sound.channels <= 2 &&
           (sound.format != QStringLiteral("PCM LE") ||
            (sound.bits == 8 || sound.bits == 16));
}

std::shared_ptr<const RuntimeAudioMixer::Source>
RuntimeAudioMixer::sourceFor(int voiceId, const Sound &sound) {
    {
        QMutexLocker lock(&mutex);
        if (const auto it = sources.constFind(voiceId); it != sources.cend())
            return it.value();
    }

    auto decoded = std::make_shared<Source>();
    decoded->channels = sound.channels;
    decoded->rate = int(std::clamp(sound.rate, 1., 192000.));
    QByteArray pcm;
    int bits = sound.bits;
    if (sound.format == QStringLiteral("ADPCM")) {
        pcm = decodeSwfAdpcm(sound);
        bits = 16;
    } else {
        pcm = sound.data;
    }
    const auto bytesPerSample = bits / 8;
    const auto frameBytes = bytesPerSample * decoded->channels;
    if ((bits != 8 && bits != 16) || frameBytes <= 0 || pcm.size() < frameBytes)
        return {};
    decoded->frames = pcm.size() / frameBytes;
    decoded->pcm.resize(qsizetype(decoded->frames * decoded->channels));
    if (bits == 16) {
        for (qsizetype i = 0; i < decoded->pcm.size(); ++i) {
            const auto lo = uint8_t(pcm[2 * i]);
            const auto hi = uint8_t(pcm[2 * i + 1]);
            decoded->pcm[i] = int16_t(uint16_t(lo | (uint16_t(hi) << 8)));
        }
    } else {
        for (qsizetype i = 0; i < decoded->pcm.size(); ++i)
            decoded->pcm[i] = int16_t((int(uint8_t(pcm[i])) - 128) << 8);
    }

    QMutexLocker lock(&mutex);
    auto &cached = sources[voiceId];
    if (!cached)
        cached = decoded;
    return cached;
}

void RuntimeAudioMixer::start(const SoundEvent &event, const Sound &sound, int voiceId) {
    if (!supports(sound))
        return;
    if (voiceId < 0)
        voiceId = event.assetId;
    queueVoice(event, voiceId, sourceFor(voiceId, sound));
}

bool RuntimeAudioMixer::startCached(const SoundEvent &event, int voiceId) {
    std::shared_ptr<const Source> decoded;
    {
        QMutexLocker lock(&mutex);
        decoded = sources.value(voiceId);
    }
    if (!decoded)
        return false;
    queueVoice(event, voiceId, std::move(decoded));
    return true;
}

bool RuntimeAudioMixer::cacheDecoded(int voiceId, QVector<int16_t> pcm, int rate, int channels) {
    if (voiceId < 0 || rate <= 0 || channels < 1 || channels > 2 || pcm.isEmpty() ||
        pcm.size() % channels != 0)
        return false;
    auto decoded = std::make_shared<Source>();
    decoded->pcm = std::move(pcm);
    decoded->channels = channels;
    decoded->rate = rate;
    decoded->frames = decoded->pcm.size() / channels;
    QMutexLocker lock(&mutex);
    sources[voiceId] = std::move(decoded);
    return true;
}

void RuntimeAudioMixer::forgetSource(int voiceId) {
    QMutexLocker lock(&mutex);
    sources.remove(voiceId);
}

void RuntimeAudioMixer::queueVoice(const SoundEvent &event, int voiceId,
                                   std::shared_ptr<const Source> decoded) {
    if (!decoded || decoded->frames <= 0)
        return;

    Voice voice;
    voice.voiceId = voiceId;
    voice.source = decoded;
    voice.inFrame = event.hasInPoint ? std::min<qint64>(event.inPoint, voice.source->frames) : 0;
    voice.outFrame = event.hasOutPoint
                         ? std::min<qint64>(event.outPoint, voice.source->frames)
                         : voice.source->frames;
    if (voice.outFrame <= voice.inFrame)
        return;
    voice.cursor = double(voice.inFrame);
    voice.loopsLeft = event.hasLoops ? std::max<qint64>(1, event.loopCount) : 1;
    voice.volume = std::clamp(event.volume, 0., 1.);
    voice.pan = std::clamp(event.pan, -1., 1.);
    voice.envelopePositions44 = event.envelopePositions44;
    voice.envelopeLeftLevels = event.envelopeLeftLevels;
    voice.envelopeRightLevels = event.envelopeRightLevels;

    QMutexLocker lock(&mutex);
    if (event.syncNoMultiple && std::any_of(voices.cbegin(), voices.cend(),
                                             [&event, voiceId](const Voice &active) {
                                                 return active.active &&
                                                        active.voiceId == voiceId;
                                             }))
        return;
    const bool traceAudio = NSR_TRACE_ENABLED("NSR_TRACE_AUDIO");
    if (traceAudio)
        voice.traceId = nextVoiceTraceId++;
    voices.push_back(std::move(voice));
    if (traceAudio)
        Logger::global().scoped("audio.mixer").debug(
            "start asset=" + std::to_string(event.assetId) +
            " voice=" + std::to_string(voiceId) +
            " instance=" + std::to_string(voices.back().traceId) +
            " stream=" + std::to_string(voiceId >= 0x10000) + " frames=" +
            std::to_string(decoded->frames) + " rate=" + std::to_string(decoded->rate) +
            " volume=" + std::to_string(event.volume) + " pan=" +
            std::to_string(event.pan) + " loops=" +
            std::to_string(event.hasLoops ? event.loopCount : 1) + " envelope=" +
            std::to_string(event.envelopePositions44.size()));
}

void RuntimeAudioMixer::startDecoded(const SoundEvent &event, int voiceId,
                                     QVector<int16_t> pcm, int rate, int channels) {
    if (!available() || !cacheDecoded(voiceId, std::move(pcm), rate, channels))
        return;
    std::shared_ptr<const Source> decoded;
    {
        QMutexLocker lock(&mutex);
        decoded = sources.value(voiceId);
    }
    if (!decoded)
        return;
    const auto frames = decoded->frames;
    queueVoice(event, voiceId, decoded);
    if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
        Logger::global().scoped("audio.mixer").debug(
            "start decoded voice=" + std::to_string(voiceId) + " frames=" +
            std::to_string(frames) + " rate=" + std::to_string(rate));
}

void RuntimeAudioMixer::stop(int voiceId) {
    QMutexLocker lock(&mutex);
    for (auto &voice : voices)
        if (voice.voiceId == voiceId)
            voice.active = false;
}

void RuntimeAudioMixer::stopAll() {
    size_t stopped = 0;
    {
        QMutexLocker lock(&mutex);
        stopped = voices.size();
        voices.clear();
    }
    if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
        Logger::global().scoped("audio.mixer").debug(
            "stopAll voices=" + std::to_string(stopped));
}

void RuntimeAudioMixer::transform(int voiceId, double volume, double pan) {
    QMutexLocker lock(&mutex);
    for (auto &voice : voices) {
        if (voice.voiceId != voiceId)
            continue;
        voice.volume = std::clamp(volume, 0., 1.);
        voice.pan = std::clamp(pan, -1., 1.);
    }
}

void RuntimeAudioMixer::setPlaybackRate(double rate) {
    QMutexLocker lock(&mutex);
    playbackRate = std::clamp(rate, .05, 100.);
}

qint64 RuntimeAudioMixer::render(char *output, qint64 bytes) {
    if (!output || bytes <= 0)
        return 0;
    constexpr int outputChannels = 2;
    const auto sampleBytes = format.sampleFormat() == QAudioFormat::Float
                                 ? qint64(sizeof(float))
                                 : qint64(sizeof(int16_t));
    const auto frameBytes = qint64(outputChannels) * sampleBytes;
    const auto frameCount = bytes / frameBytes;
    if (frameCount <= 0)
        return 0;
    std::fill(output, output + frameCount * frameBytes, char(0));
    QVector<double> mix(qsizetype(frameCount * outputChannels), 0.);
    double blockPeak = 0.;
    double blockGain = 1.;
    bool logLimiter = false;
    const bool traceAudio = NSR_TRACE_ENABLED("NSR_TRACE_AUDIO");
    struct VoiceOutputTrace {
        quint64 instance = 0;
        int voiceId = 0;
        double peak = 0.;
        qint64 frames = 0;
    };
    std::vector<VoiceOutputTrace> firstVoiceBlockTraces;
    std::vector<VoiceOutputTrace> firstNonzeroVoiceTraces;
    std::vector<VoiceOutputTrace> completedVoiceTraces;

    {
        QMutexLocker lock(&mutex);
        const auto envelopeGain = [](const Voice &voice, bool left) {
            const auto &positions = voice.envelopePositions44;
            const auto &levels = left ? voice.envelopeLeftLevels
                                      : voice.envelopeRightLevels;
            if (positions.isEmpty() || positions.size() != levels.size())
                return 1.;
            const auto elapsedSourceFrames =
                double(voice.loopsPlayed * (voice.outFrame - voice.inFrame)) +
                (voice.cursor - double(voice.inFrame));
            const auto position44 = elapsedSourceFrames * 44100. / voice.source->rate;
            qsizetype upper = 0;
            while (upper < positions.size() && positions[upper] < position44)
                ++upper;
            if (upper == 0)
                return double(levels[0]) / 32768.;
            if (upper >= positions.size())
                return double(levels.back()) / 32768.;
            const auto lower = upper - 1;
            const auto x0 = double(positions[lower]);
            const auto x1 = double(positions[upper]);
            const auto t = x1 > x0 ? std::clamp((position44 - x0) / (x1 - x0), 0., 1.) : 0.;
            const auto level = double(levels[lower]) +
                               (double(levels[upper]) - double(levels[lower])) * t;
            return level / 32768.;
        };
        for (auto &voice : voices) {
            if (!voice.active || !voice.source) {
                if (traceAudio && voice.traceId)
                    completedVoiceTraces.push_back({voice.traceId, voice.voiceId,
                                                    voice.tracePeak, voice.traceFrames});
                continue;
            }
            auto &source = *voice.source;
            double voicePeak = 0.;
            qint64 voiceFrames = 0;
            const auto step = double(source.rate) / double(format.sampleRate()) * playbackRate;
            const auto span = voice.outFrame - voice.inFrame;
            for (qint64 frame = 0; frame < frameCount; ++frame) {
                if (voice.cursor >= double(voice.outFrame)) {
                    if (voice.loopsLeft > 1) {
                        --voice.loopsLeft;
                        ++voice.loopsPlayed;
                        voice.cursor = double(voice.inFrame);
                    } else {
                        voice.active = false;
                        break;
                    }
                }
                const auto sourceFrame = qint64(voice.cursor);
                const auto nextFrame = std::min(sourceFrame + 1, voice.outFrame - 1);
                const auto fraction = voice.cursor - double(sourceFrame);
                const auto sample = [&source, sourceFrame, nextFrame, fraction](int channel) {
                    const auto sourceChannel = source.channels == 1 ? 0 : channel;
                    const auto a = double(source.pcm[sourceFrame * source.channels + sourceChannel]);
                    const auto b = double(source.pcm[nextFrame * source.channels + sourceChannel]);
                    return a + (b - a) * fraction;
                };
                const auto panLeft = voice.pan > 0. ? 1. - voice.pan : 1.;
                const auto panRight = voice.pan < 0. ? 1. + voice.pan : 1.;
                const auto gainLeft = voice.volume * panLeft * envelopeGain(voice, true);
                const auto gainRight = voice.volume * panRight * envelopeGain(voice, false);
                const auto left = sample(0) * gainLeft;
                const auto right = sample(1) * gainRight;
                if (traceAudio)
                    voicePeak = std::max(voicePeak, std::max(std::abs(left), std::abs(right)));
                mix[frame * outputChannels] += left;
                mix[frame * outputChannels + 1] += right;
                ++voiceFrames;
                voice.cursor += step;
                if (span <= 0)
                    voice.active = false;
            }
            if (traceAudio && !firstVoiceBlockTraceLogged.contains(voice.traceId)) {
                firstVoiceBlockTraceLogged.insert(voice.traceId);
                firstVoiceBlockTraces.push_back(
                    {voice.traceId, voice.voiceId, voicePeak});
            }
            if (traceAudio && voicePeak > 0. &&
                !firstNonzeroVoiceTraceLogged.contains(voice.traceId)) {
                firstNonzeroVoiceTraceLogged.insert(voice.traceId);
                firstNonzeroVoiceTraces.push_back(
                    {voice.traceId, voice.voiceId, voicePeak});
            }
            if (traceAudio) {
                voice.tracePeak = std::max(voice.tracePeak, voicePeak);
                voice.traceFrames += voiceFrames;
                if (!voice.active)
                    completedVoiceTraces.push_back({voice.traceId, voice.voiceId,
                                                    voice.tracePeak, voice.traceFrames});
            }
        }
        voices.erase(std::remove_if(voices.begin(), voices.end(),
                                    [](const Voice &voice) { return !voice.active; }),
                     voices.end());

        for (const auto sample : mix)
            blockPeak = std::max(blockPeak, std::abs(sample));
        if (format.sampleFormat() == QAudioFormat::Int16) {
            constexpr double peakLimit = 32767.;
            const auto targetGain = blockPeak > peakLimit ? peakLimit / blockPeak : 1.;
            constexpr double releaseSeconds = .1;
            const auto release = 1. - std::exp(-double(frameCount) /
                                               (double(format.sampleRate()) * releaseSeconds));
            if (targetGain < limiterGain)
                limiterGain = targetGain; // Immediate attack avoids hard clipping.
            else
                limiterGain += (targetGain - limiterGain) * release;
            blockGain = std::min(targetGain, limiterGain);
            if (blockPeak > peakLimit && !limiterTraceLogged) {
                limiterTraceLogged = true;
                logLimiter = true;
            }
        }
    }

    if (logLimiter && NSR_TRACE_ENABLED("NSR_TRACE_AUDIO"))
        Logger::global().scoped("audio.mixer").debug(
            "peak-limited mix peak=" + std::to_string(blockPeak) +
            " gain=" + std::to_string(blockGain));
    const auto traceVoiceOutput = [frameCount](const char *kind,
                                                const VoiceOutputTrace &trace) {
        const auto voiceId = trace.voiceId;
        const auto isStream = voiceId >= 0x10000;
        const auto assetId = isStream ? voiceId - 0x10000 : voiceId;
        Logger::global().scoped("audio.mixer").debug(
            std::string(kind) + " voice output voice=" + std::to_string(voiceId) +
            " instance=" + std::to_string(trace.instance) +
            " asset=" + std::to_string(assetId) +
            " stream=" + std::to_string(isStream) +
            " frames=" + std::to_string(frameCount) +
            " peak=" + std::to_string(trace.peak));
    };
    for (const auto &trace : firstVoiceBlockTraces)
        traceVoiceOutput("first", trace);
    for (const auto &trace : firstNonzeroVoiceTraces)
        traceVoiceOutput("first nonzero", trace);
    for (const auto &trace : completedVoiceTraces) {
        const auto isStream = trace.voiceId >= 0x10000;
        const auto assetId = isStream ? trace.voiceId - 0x10000 : trace.voiceId;
        Logger::global().scoped("audio.mixer").debug(
            "voice complete voice=" + std::to_string(trace.voiceId) +
            " instance=" + std::to_string(trace.instance) +
            " asset=" + std::to_string(assetId) +
            " stream=" + std::to_string(isStream) +
            " renderedFrames=" + std::to_string(trace.frames) +
            " peak=" + std::to_string(trace.peak));
    }
    if (format.sampleFormat() == QAudioFormat::Float) {
        auto *samples = reinterpret_cast<float *>(output);
        for (qsizetype i = 0; i < mix.size(); ++i)
            samples[i] = float(mix[i] / 32768.);
    } else {
        auto *samples = reinterpret_cast<int16_t *>(output);
        for (qsizetype i = 0; i < mix.size(); ++i)
            samples[i] = int16_t(std::clamp(std::lround(mix[i] * blockGain), -32768l, 32767l));
    }
    return frameCount * frameBytes;
}

} // namespace nsr
