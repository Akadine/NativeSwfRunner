#include "audio.h"

#include <QAudioBuffer>
#include <QAudioDecoder>
#include <QAudioOutput>
#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QMediaPlayer>
#include <QFile>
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
    nsr::Sound flac;
    flac.format = "FLAC";
    flac.data = QByteArray("fLaC\0container-probe");
    nsr::Sound midi;
    midi.format = "MIDI";
    midi.data = QByteArray::fromHex("4d54686400000006000000010060"
                                    "4d54726b0000000400ff2f00");
    if (nsr::audioPayload(flac) != flac.data || nsr::audioPayload(midi) != midi.data)
        return 1;
    QBuffer source2;
    source2.setData(wav);
    source2.open(QIODevice::ReadOnly);
    QMediaPlayer player1;
    QMediaPlayer player2;
    QAudioOutput output1;
    QAudioOutput output2;
    player1.setAudioOutput(&output1);
    player2.setAudioOutput(&output2);
    source.seek(0);
    source2.seek(0);
    player1.setSourceDevice(&source, QUrl("mix-one.wav"));
    player2.setSourceDevice(&source2, QUrl("mix-two.wav"));
    output1.setVolume(.25);
    output2.setVolume(.75);
    player1.play();
    player2.play();
    if (output1.volume() != .25f || output2.volume() != .75f || &output1 == &output2)
        return 1;
    player1.stop();
    player2.stop();
    return 0;
}
