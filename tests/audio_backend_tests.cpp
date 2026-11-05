#include "audio.h"

#include <QAudioBuffer>
#include <QAudioDecoder>
#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>
#include <iostream>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    nsr::Sound sound;
    sound.rate = 8000.;
    sound.bits = 8;
    sound.channels = 1;
    sound.data = QByteArray(800, char(128));
    const auto wav = nsr::makePcmWave(sound);
    QBuffer source;
    source.setData(wav);
    if (!source.open(QIODevice::ReadOnly))
        return 2;
    QAudioDecoder decoder;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.setInterval(5000);
    bool decoded = false;
    bool failed = false;
    QObject::connect(&decoder, &QAudioDecoder::bufferReady, [&] {
        const auto buffer = decoder.read();
        if (buffer.isValid() && buffer.sampleCount() > 0)
            decoded = true;
    });
    QObject::connect(&decoder, &QAudioDecoder::finished, &loop, &QEventLoop::quit);
    QObject::connect(&decoder,
                     static_cast<void (QAudioDecoder::*)(QAudioDecoder::Error)>(&QAudioDecoder::error),
                     [&](QAudioDecoder::Error) {
                         failed = true;
                         std::cerr << "audio decoder: " << decoder.errorString().toStdString() << '\n';
                         loop.quit();
                     });
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    decoder.setSourceDevice(&source);
    decoder.start();
    timeout.start();
    loop.exec();
    if (failed || !decoded)
        return 1;
    return 0;
}
