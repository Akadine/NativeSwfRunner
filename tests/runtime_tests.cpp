#include "avm2.h"
#include "artifact.h"
#include "audio.h"
#include "asset_resolver.h"
#include "filter.h"
#include "library.h"
#include "logger.h"
#include "reader.h"
#include "session.h"
#include "timer.h"
#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
static void check(bool v, const char *s) {
    if (!v)
        throw std::runtime_error(s);
}
static QByteArray bytes(const QString &p) {
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly))
        throw std::runtime_error("Cannot open fixture");
    return f.readAll();
}
int main(int argc, char **argv) {
    QApplication app(argc, argv);
    try {
        if (argc != 2)
            return 2;
        {
            const auto registration = nsr::Abc::parse(
                bytes(QString::fromLocal8Bit(argv[1]) + "/frame-script-registration.abc"),
                "frame-script-registration");
            nsr::Avm2Interpreter runtime(registration);
            auto clip = std::make_shared<nsr::AvmObject>();
            int calls = 0;
            nsr::AvmFunction callback = [&calls](const std::vector<double> &) {
                return double(++calls);
            };
            for (const auto frame : {0., 1., 3.})
                runtime.run(registration.bodies.front(), {frame, callback}, clip);
            check(calls == 0, "addFrameScript executed callbacks during registration");
            check(runtime.executeTimelineFrame(clip, 0) && calls == 1 &&
                      runtime.executeTimelineFrame(clip, 0) && calls == 1 &&
                      runtime.executeTimelineFrame(clip, 1) && calls == 2 &&
                      runtime.executeTimelineFrame(clip, 2) && calls == 2 &&
                      runtime.executeTimelineFrame(clip, 3) && calls == 3,
                  "Frame callbacks did not follow distinct frame entries");
            runtime.executeTimelineFrame(clip, 0);
            check(calls == 4, "Reentering a scripted frame did not run its callback");
            runtime.run(registration.bodies.front(), {3., nsr::AvmValue{}}, clip);
            runtime.executeTimelineFrame(clip, 3);
            check(calls == 4, "Non-callable addFrameScript did not remove the callback");
            check(runtime.bootstrapDocumentClass("MovieClip"),
                  "Timeline navigation fixture did not construct its document root");
            const auto root = std::get<nsr::AvmObjectPtr>(runtime.globalProperty("root"));
            const auto nestedClip = runtime.instantiateClass("MovieClip");
            root->addChild(nestedClip);
            nsr::avmCall(nestedClip->get("gotoAndStop"), {3.});
            check(!runtime.takeFrameRequest() &&
                      nsr::avmNumber(nestedClip->get("currentFrame")) == 3. &&
                      !nsr::avmTruthy(nestedClip->get("playing")),
                  "Nested MovieClip navigation rewound the document timeline");
            nsr::avmCall(root->get("gotoAndPlay"), {2.});
            check(runtime.takeFrameRequest() == std::optional<uint64_t>(1),
                  "Document MovieClip navigation did not request its frame");
        }
        {
            nsr::Reader malformed(QByteArray::fromHex("ffffffff7f"));
            bool rejected = false;
            try {
                malformed.var();
            } catch (const std::exception &error) {
                rejected = QString::fromUtf8(error.what()).contains("Oversized variable integer") &&
                           QString::fromUtf8(error.what()).contains("byte 4");
            }
            check(rejected && malformed.pos == 5,
                  "Oversized variable integer was not bounded and classified");
        }
        {
            const auto candidates = nsr::AssetResolver::plan(
                "https://game.example/assets/config.json", "/tmp/movie");
            check(candidates.size() == 3 && candidates[0].source == "original" &&
                      candidates[1].source == "internet-archive-availability" &&
                      candidates[2].source == "wayback-replay" &&
                      nsr::AssetResolver::diagnostic("https://game.example/assets/config.json",
                                                     candidates)
                          .contains("attempted original="),
                  "Preservation archive asset candidate planning failed");
            const auto local = nsr::AssetResolver::plan("data/config.json", "/tmp/movie");
            check(local.size() == 1 && !local.front().remote &&
                      local.front().location == "/tmp/movie/data/config.json",
                  "Local asset candidate planning failed");
            nsr::AssetResolveOptions rootOptions;
            rootOptions.enforceAssetRoot = true;
            const auto escaped = nsr::AssetResolver::resolve("/etc/passwd", "/tmp/movie",
                                                              rootOptions);
            check(!escaped.ok && escaped.error.contains("resource escapes asset root"),
                  "Asset resolver allowed a path outside the SWF root");
            const auto disabled = nsr::AssetResolver::resolve(
                "https://game.example/assets/config.json", "/tmp/movie");
            check(!disabled.ok && disabled.error == "network fallback disabled" &&
                      disabled.attempts.size() == 3,
                  "Network fallback was not disabled deterministically");
            nsr::AssetResolveOptions options;
            options.allowNetwork = true;
            options.maxRedirects = 2;
            options.useCache = true;
            options.cacheDirectory = "/tmp/nsr-test-cache";
            bool sawBounds = false;
            const auto injected = nsr::AssetResolver::resolve(
                "https://game.example/assets/config.json", "/tmp/movie", options,
                [&sawBounds](const nsr::AssetCandidate &candidate, const nsr::AssetResolveOptions &seen,
                   QString &error) {
                    sawBounds = seen.maxRedirects == 2 && seen.useCache &&
                                seen.cacheDirectory == "/tmp/nsr-test-cache";
                    if (candidate.source == "wayback-replay")
                        return QByteArray("archived-config");
                    error = "not found";
                    return QByteArray();
                });
            check(injected.ok && sawBounds && injected.source == "wayback-replay" &&
                      injected.data == QByteArray("archived-config") && injected.attempts.size() == 3,
                  "Injected archive resolver fallback failed");
        }
        {
            nsr::Sound pcm;
            pcm.rate = 11025.;
            pcm.bits = 8;
            pcm.channels = 1;
            pcm.data = QByteArray::fromHex("0080ff");
            const auto wav = nsr::makePcmWave(pcm);
            check(wav.startsWith("RIFF") && wav.mid(8, 4) == "WAVE" &&
                      wav.mid(12, 4) == "fmt " && wav.mid(36, 4) == "data" &&
                      uint8_t(wav.at(44)) == 0 && uint8_t(wav.at(46)) == 0xff,
                  "PCM backend WAV conversion failed");
            pcm.bits = 24;
            check(nsr::makePcmWave(pcm).isEmpty(), "Invalid PCM metadata was accepted");
            check(nsr::isPlayableSoundFormat("MP3") && nsr::isPlayableSoundFormat("PCM LE") &&
                      nsr::isPlayableSoundFormat("ADPCM") &&
                      nsr::isPlayableSoundFormat("WAV") && nsr::isPlayableSoundFormat("FLAC") &&
                      nsr::isPlayableSoundFormat("MIDI") &&
                      nsr::isPlayableSoundFormat("Nellymoser 16k") &&
                      nsr::isPlayableSoundFormat("Nellymoser 8k") &&
                      nsr::isPlayableSoundFormat("Speex") &&
                      !nsr::isPlayableSoundFormat("codec 1"),
                  "Sound codec classification failed");
            nsr::Sound container;
            container.format = "FLAC";
            container.data = QByteArray("fLaC\0demo");
            check(nsr::audioPayload(container) == container.data,
                  "FLAC container payload was rewritten");
            container.format = "WAV";
            container.data = QByteArray("RIFFdemo");
            check(nsr::audioPayload(container) == container.data,
                  "WAV container payload was rewritten");
            container.format = "Speex";
            container.data = QByteArray("speex-payload");
            check(nsr::audioPayload(container) == container.data,
                  "Backend-dependent Speex payload was not preserved");
            nsr::Sound adpcm;
            adpcm.format = "ADPCM";
            adpcm.rate = 8000.;
            adpcm.bits = 16;
            adpcm.channels = 1;
            adpcm.samples = 2;
            // 2-bit SWF ADPCM: code width, zero predictor, zero step index,
            // and one zero delta. The decoder must ignore byte padding using
            // the declared sample count.
            adpcm.data = QByteArray::fromHex("00000000");
            const auto decodedAdpcm = nsr::decodeSwfAdpcm(adpcm);
            if (!(decodedAdpcm.size() == 4 && decodedAdpcm == QByteArray::fromHex("00000300") &&
                  nsr::audioPayload(adpcm).startsWith("RIFF")))
                throw std::runtime_error("SWF ADPCM decoding failed: bytes=" +
                                         std::to_string(decodedAdpcm.size()) +
                                         " payload=" +
                                         std::to_string(nsr::audioPayload(adpcm).size()) +
                                         " hex=" + decodedAdpcm.toHex().toStdString());
            adpcm.data = QByteArray::fromHex("00");
            check(nsr::decodeSwfAdpcm(adpcm).isEmpty() && nsr::audioPayload(adpcm).isEmpty(),
                  "Malformed SWF ADPCM was accepted");
        }
        {
            QImage source(8, 8, QImage::Format_ARGB32_Premultiplied);
            source.fill(Qt::transparent);
            source.setPixelColor(4, 4, QColor(255, 255, 255, 255));
            check(!nsr::renderBlurFilter(source, 3).isNull(), "Blur filter rendering failed");
            check(!nsr::renderGlowFilter(source, QColor(255, 0, 0, 180), 3).isNull(),
                  "Glow filter rendering failed");
            check(!nsr::renderDropShadowFilter(source, QColor(0, 0, 0, 180), 1, 2).isNull(),
                  "Drop shadow filter rendering failed");
        }
        {
            const auto parsed = nsr::avmJsonParse(R"({"name":"demo","items":[1,true,null]})");
            check(std::holds_alternative<nsr::AvmObjectPtr>(parsed), "JSON object parse failed");
            const auto object = std::get<nsr::AvmObjectPtr>(parsed);
            check(object && nsr::avmString(object->get("name")) == "demo",
                  "JSON object properties failed");
            const auto items = std::get<nsr::AvmObjectPtr>(object->get("items"));
            check(items && nsr::avmNumber(items->get("length")) == 3. &&
                      nsr::avmTruthy(items->get("1")),
                  "JSON array conversion failed");
            check(nsr::avmJsonStringify(parsed).contains("\"name\":\"demo\""),
                  "JSON stringify failed");
            check(std::holds_alternative<std::monostate>(nsr::avmJsonParse("{bad")),
                  "Malformed JSON was accepted");
        }
        {
            auto target = std::make_shared<nsr::AvmObject>();
            bool sawEvent = false;
            target->addEventListener("click", nsr::AvmEventFunction([&](const nsr::AvmObjectPtr &event) {
                sawEvent = event && nsr::avmString(event->get("type")) == "click" &&
                           std::get<nsr::AvmObjectPtr>(event->get("target")) == target;
                event->set("propagationStopped", true);
                event->set("defaultPrevented", true);
                return 0.;
            }));
            check(target->dispatchEvent("click") == 1 && sawEvent,
                  "Event object listener dispatch failed");
        }
        QString dir = QString::fromLocal8Bit(argv[1]);
        {
            const auto swfInfo = nsr::AssetResolver::inspectSwfPayload(bytes(dir + "/square-C.swf"));
            check(swfInfo.isSwf && swfInfo.valid && swfInfo.version == 13 && swfInfo.frames == 1 &&
                      !swfInfo.sourceHash.isEmpty(),
                  "Fetched SWF payload inspection failed");
            const auto nested = nsr::Movie::loadBytes(bytes(dir + "/square-C.swf"),
                                                      "https://archive.example/square-C.swf");
            check(nested->complete && nested->path.startsWith("https://archive.example/") &&
                      nested->hash == swfInfo.sourceHash && !nested->render(0, {64, 64}).isNull(),
                  "Byte-backed nested Movie handoff failed");
            const auto badSwf = nsr::AssetResolver::inspectSwfPayload(bytes(dir + "/truncated.swf"));
            check(badSwf.isSwf && !badSwf.valid && !badSwf.error.isEmpty(),
                  "Malformed fetched SWF payload was accepted");
        }
        QTemporaryDir libraryRoot;
        check(libraryRoot.isValid(), "Temporary SWF library unavailable");
        QDir(libraryRoot.path()).mkpath("SWFs/nested");
        for (const auto &path : {libraryRoot.path() + "/SWFs/zeta.swf",
                                 libraryRoot.path() + "/SWFs/nested/Alpha.SWF"}) {
            QFile file(path);
            check(file.open(QIODevice::WriteOnly), "Cannot create library fixture");
        }
        nsr::SwfLibrary library(libraryRoot.path(), libraryRoot.path() + "/missing");
        const auto libraryFiles = library.files();
        check(libraryFiles.size() == 2 && libraryFiles[0].endsWith("Alpha.SWF") &&
                  libraryFiles[1].endsWith("zeta.swf"),
              "SWF library discovery mismatch");
        const auto libraryEntries = library.entries();
        check(libraryEntries.size() == 2 && libraryEntries[0].folder == "(root)" &&
                  libraryEntries[1].folder == "nested",
              "SWF library folder grouping mismatch");
        {
            nsr::TimerScheduler timers;
            int oneShot = 0, repeating = 0;
            timers.schedule(.1, false, [&] { ++oneShot; });
            auto id = timers.schedule(.05, true, [&] { ++repeating; });
            timers.advance(.2);
            check(oneShot == 1 && repeating == 4, "Timer scheduler dispatch failed");
            timers.cancel(id);
            timers.advance(.2);
            check(repeating == 4, "Timer cancellation failed");
            int restoredCallbacks = 0;
            nsr::TimerScheduler savedTimers;
            savedTimers.schedule(.1, false, [&] { ++restoredCallbacks; });
            const auto timerState = savedTimers.snapshot();
            nsr::TimerScheduler restoredTimers;
            restoredTimers.restoreSnapshot(timerState);
            restoredTimers.advance(.1);
            check(restoredCallbacks == 1, "Timer callback was not restored from state");
            nsr::TimerScheduler namedTimers;
            namedTimers.scheduleNamed(.1, false, "demo.callback", [] {});
            auto namedState = namedTimers.snapshot();
            int namedCallbacks = 0;
            nsr::TimerScheduler namedRestored;
            namedRestored.restoreSnapshot(namedState, [&namedCallbacks](const QString &name) {
                return name == "demo.callback" ? nsr::TimerScheduler::Callback([&namedCallbacks] {
                    ++namedCallbacks;
                }) : nsr::TimerScheduler::Callback{};
            });
            namedRestored.advance(.1);
            check(namedCallbacks == 1, "Named timer callback factory did not restore callback");
        }
        {
            nsr::Session inputSession;
            for (int i = 0; i < 1025; ++i)
                inputSession.enqueueInput({"key:A", i, i + 1, true});
            auto queued = inputSession.takeInput();
            check(queued.size() == 1024 && queued.front().x == 1 && queued.back().x == 1024,
                  "Input queue limit did not discard the oldest event");
            inputSession.open(dir + "/square-C.swf");
            inputSession.pause();
            inputSession.enqueueInput({"mouse", 12, 7, true, 5});
            inputSession.advance(.01);
            check(inputSession.takeInput().size() == 1,
                  "Paused session consumed input unexpectedly");
            inputSession.enqueueInput({"mouse", 12, 7, true});
            inputSession.resume();
            inputSession.advance(.01);
            check(inputSession.takeInput().empty(), "Input event was not consumed on a frame");
            inputSession.enqueueInput({"key:A", 0, 0, true});
            inputSession.enqueueInput({"key:A", 0, 0, false});
            inputSession.enqueueInput({"key:A", 0, 0, true});
            check(inputSession.takeInput().size() == 3, "Key-repeat input sequence was not preserved");
            inputSession.setFocus(false);
            inputSession.enqueueInput({"key:B", 0, 0, true});
            inputSession.resume();
            inputSession.advance(.01);
            check(inputSession.focused == false && inputSession.takeInput().empty(),
                  "Unfocused keyboard input was not consumed safely");
            inputSession.pause();
            inputSession.enqueueInput({"mouse", 4, 9, true, 3});
            const auto inputStatePath = libraryRoot.path() + "/input-state.nsstate";
            inputSession.save(inputStatePath);
            nsr::Session inputRestored;
            inputRestored.restore(inputStatePath);
            const auto restoredInput = inputRestored.takeInput();
            check(!inputRestored.focused && restoredInput.size() == 1 &&
                      restoredInput.front().modifiers == 3,
                  "Save state did not preserve focus and queued input");
        }
        {
            QStringList records;
            auto logger = nsr::Logger::global();
            logger.setMinimum(nsr::LogLevel::Debug);
            logger.setSink([&records](const nsr::LogRecord &record) {
                records << QString::fromStdString(record.scope + ":" + record.message);
            });
            logger.scoped("test").debug("scoped message");
            check(records.size() == 1 && records[0] == "test:scoped message",
                  "Scoped logger sink failed");
            auto logPath = libraryRoot.path() + "/runner.log";
            check(logger.setFile(logPath.toStdString()), "Logger file sink unavailable");
            logger.scoped("test").warn("file message");
            logger.closeFile();
            check(bytes(logPath).contains("file message"), "Logger file sink failed");
            logger.setSink({});
        }
        auto abc = nsr::Abc::parse(bytes(dir + "/numeric.abc"), "test");
        check(abc.methods.size() == 2 && abc.bodies.size() == 2, "ABC method count");
        {
            nsr::Abc displayAbc;
            displayAbc.classInfo.push_back({"Root", "MovieClip", {}, 0, 0, {}, {}});
            displayAbc.methods.push_back({});
            displayAbc.bodies.push_back({0, 0, 1, 0, 0, 0, QByteArray::fromHex("47"), {}});
            nsr::Avm2Interpreter displayInterpreter(displayAbc);
            displayInterpreter.run(displayAbc.bodies.front());
            check(displayInterpreter.bootstrapDocumentClass("Root"),
                  "AVM2 document root bootstrap failed");
            const auto rootValue = displayInterpreter.globalProperty("root");
            const auto stageValue = displayInterpreter.globalProperty("stage");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
            check(root && *root && stage && *stage && (*stage)->childCount() == 1 &&
                      std::get<nsr::AvmObjectPtr>((*root)->get("parent")) == *stage,
                  "AVM2 document root was not attached to the Stage display hierarchy");
        }
        {
            auto body = abc.bodies[1];
            body.code = QByteArray::fromHex("242a48");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(body, {18.5})) == 42.,
                  "AVM2 basic interpreter failed");
            nsr::Body extendedIntegerBody;
            extendedIntegerBody.locals = 2;
            extendedIntegerBody.code = QByteArray::fromHex("2402c048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0xc0 increment_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402c148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1.,
                  "AVM2 opcode 0xc1 decrement_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24029348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1.,
                  "AVM2 opcode 0x93 decrement consumed a nonexistent operand");
            extendedIntegerBody.code = QByteArray::fromHex("24029048");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2.,
                  "AVM2 opcode 0x90 negate did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24029148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0x91 increment did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("c301d148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody, {3.})) == 2.,
                  "AVM2 opcode 0xc3 declocal_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402c448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2.,
                  "AVM2 opcode 0xc4 negate_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24022403c548");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 5.,
                  "AVM2 opcode 0xc5 add_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24052402c648");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 3.,
                  "AVM2 opcode 0xc6 subtract_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24032404c748");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 12.,
                  "AVM2 opcode 0xc7 multiply_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("25800148");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 128.,
                  "AVM2 pushshort did not consume its variable-length operand");
            extendedIntegerBody.code = QByteArray::fromHex("25808080800448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 1073741824.,
                  "AVM2 pushshort rejected the ASC U32 operand form");
            extendedIntegerBody.code = QByteArray::fromHex("25808080800848");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == -2147483648.,
                  "AVM2 pushshort did not preserve ASC U32 signed conversion");
            nsr::Body scopeObjectBody;
            scopeObjectBody.locals = 1;
            for (int i = 0; i < 128; ++i)
                scopeObjectBody.code.append(QByteArray::fromHex("2030"));
            scopeObjectBody.code.append(QByteArray::fromHex("658048"));
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(scopeObjectBody)),
                  "AVM2 getscopeobject did not consume its U8 operand");
            extendedIntegerBody.code = QByteArray::fromHex("2402e348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe3 convert_u did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e248");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe2 convert_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 2.,
                  "AVM2 opcode 0xe4 convert_d did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2402e548");
            check(nsr::avmTruthy(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0xe5 convert_b did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242adf48");
            check(nsr::avmString(interpreter.run(extendedIntegerBody)) == "42",
                  "AVM2 opcode 0xdf convert_s did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("d848");
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0xd8 getglobalscope did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("670048");
            check(std::holds_alternative<nsr::AvmObjectPtr>(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0x67 getouterscope did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("2478242a48");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x78 checkfilter did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("24018148");
            check(nsr::avmTruthy(interpreter.run(extendedIntegerBody)),
                  "AVM2 opcode 0x81 coerce_b did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8348");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x83 coerce_i did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8448");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x84 coerce_d did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8548");
            check(nsr::avmString(interpreter.run(extendedIntegerBody)) == "42",
                  "AVM2 opcode 0x85 coerce_s did not execute");
            extendedIntegerBody.code = QByteArray::fromHex("242a8848");
            check(nsr::avmNumber(interpreter.run(extendedIntegerBody)) == 42.,
                  "AVM2 opcode 0x88 coerce_u did not execute");
            nsr::Body latePropertyBody;
            latePropertyBody.locals = 2;
            latePropertyBody.code = QByteArray::fromHex("d12400240769d148");
            auto lateObject = std::make_shared<nsr::AvmObject>();
            const auto lateResult = interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(std::get<nsr::AvmObjectPtr>(lateResult) == lateObject &&
                      nsr::avmNumber(lateObject->get("0")) == 7.,
                  "AVM2 opcode 0x69 setpropertylate did not execute");
            latePropertyBody.code = QByteArray::fromHex("d124006bd148");
            interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(!lateObject->contains("0"), "AVM2 opcode 0x6b deletepropertylate did not execute");
            lateObject->setDictionaryValue(nsr::AvmValue(0.), 7.);
            interpreter.run(latePropertyBody, {nsr::AvmValue(lateObject)});
            check(!lateObject->containsDictionaryValue(nsr::AvmValue(0.)),
                  "AVM2 opcode 0x6b did not delete a typed Dictionary entry");
            auto arguments = abc;
            arguments.names.push_back("arguments");
            arguments.names.push_back("length");
            arguments.methods[1].flags = 0x01; // NEED_ARGUMENTS
            auto argumentsBody = arguments.bodies[1];
            argumentsBody.code.clear();
            argumentsBody.code.append(char(0x60));
            argumentsBody.code.append(char(arguments.names.size() - 2));
            argumentsBody.code.append(char(0x66));
            argumentsBody.code.append(char(arguments.names.size() - 1));
            argumentsBody.code.append(char(0x48));
            nsr::Avm2Interpreter argumentsInterpreter(arguments);
            const auto argumentCount = nsr::avmNumber(argumentsInterpreter.run(argumentsBody, {1., 2., 3.}));
            check(argumentCount == 3.,
                  ("AVM2 arguments object was not exposed to the method scope: " +
                   std::to_string(argumentCount))
                      .c_str());
            nsr::Body undefinedLocal;
            undefinedLocal.locals = 2;
            undefinedLocal.code = QByteArray::fromHex("d148");
            check(std::holds_alternative<std::monostate>(argumentsInterpreter.run(undefinedLocal)),
                  "AVM2 uninitialized object local did not evaluate as undefined");
            nsr::Body callableConstruct;
            callableConstruct.locals = 1;
            // newfunction produces an AvmCallable, and construct must accept
            // it even when the function returns a scalar (constructor calls
            // still produce an object instance in that case).
            callableConstruct.code = QByteArray::fromHex("4001420048");
            const auto callableInstance = argumentsInterpreter.run(callableConstruct);
            check(std::holds_alternative<nsr::AvmObjectPtr>(callableInstance) &&
                      std::get<nsr::AvmObjectPtr>(callableInstance),
                  "AVM2 construct did not accept a callable constructor");
            nsr::Body globalConstruct;
            globalConstruct.locals = 1;
            globalConstruct.code = QByteArray::fromHex("d8420048");
            const auto globalInstance = argumentsInterpreter.run(globalConstruct);
            check(std::holds_alternative<nsr::AvmObjectPtr>(globalInstance) &&
                      std::get<nsr::AvmObjectPtr>(globalInstance),
                  "AVM2 construct did not degrade an unresolved global operand");
            auto builtinConstruct = arguments;
            builtinConstruct.names.push_back("Array");
            nsr::Body builtinBody;
            builtinBody.locals = 1;
            builtinBody.code = QByteArray::fromHex("644a") +
                               QByteArray(1, char(builtinConstruct.names.size() - 1)) +
                               QByteArray::fromHex("0048"); // getglobalscope; constructprop Array; returnvalue
            nsr::Avm2Interpreter builtinInterpreter(builtinConstruct);
            const auto builtinArray = builtinInterpreter.run(builtinBody);
            const auto builtinObject = std::get_if<nsr::AvmObjectPtr>(&builtinArray);
            check(builtinObject && *builtinObject && nsr::avmNumber((*builtinObject)->get("length")) == 0.,
                  "AVM2 unqualified builtin constructprop did not resolve Array");
            nsr::Body objectReturn;
            objectReturn.locals = 1;
            objectReturn.code = QByteArray::fromHex("2048");
            check(std::holds_alternative<std::nullptr_t>(argumentsInterpreter.run(objectReturn)),
                  "AVM2 object return method did not preserve null");
            nsr::Body objectParameter;
            objectParameter.locals = 2;
            objectParameter.code = QByteArray::fromHex("d148");
            auto objectArgument = std::make_shared<nsr::AvmObject>();
            check(std::get<nsr::AvmObjectPtr>(argumentsInterpreter.run(
                      objectParameter, {nsr::AvmValue(objectArgument)})) == objectArgument,
                  "AVM2 object parameter method did not preserve the object value");
            nsr::Body jumpBody;
            jumpBody.locals = 1;
            jumpBody.code = QByteArray::fromHex("242a1003000024002948");
            check(nsr::avmNumber(argumentsInterpreter.run(jumpBody)) == 42.,
                  "AVM2 opcode 0x10 branch did not reach its target");
            nsr::Body legacyAddBody;
            legacyAddBody.locals = 1;
            legacyAddBody.code = QByteArray::fromHex("242a242b9a48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 85.,
                  "AVM2 opcode 0x9a legacy add did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9b48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == -1.,
                  "AVM2 opcode 0x9b legacy subtract did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9c48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 1806.,
                  "AVM2 opcode 0x9c legacy multiply did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9d48");
            check(std::abs(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) -
                           (42. / 43.)) < 1e-12,
                  "AVM2 opcode 0x9d legacy divide did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9e48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 85.,
                  "AVM2 opcode 0x9e integer add did not execute");
            legacyAddBody.code = QByteArray::fromHex("242a242b9f48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == -1.,
                  "AVM2 opcode 0x9f integer subtract did not execute");
            nsr::Body incrementLocalBody;
            incrementLocalBody.locals = 2;
            incrementLocalBody.code = QByteArray::fromHex("c201d148");
            check(nsr::avmNumber(argumentsInterpreter.run(incrementLocalBody, {3.})) == 4.,
                  "AVM2 opcode 0xc2 inclocal_i did not execute");
            legacyAddBody.code = QByteArray::fromHex("24082401a648");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 4.,
                  "AVM2 opcode 0xa6 right shift did not execute");
            legacyAddBody.code = QByteArray::fromHex("24052403a948");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 7.,
                  "AVM2 opcode 0xa9 bitwise or did not execute");
            legacyAddBody.code = QByteArray::fromHex("24052403aa48");
            check(nsr::avmNumber(argumentsInterpreter.run(legacyAddBody)) == 6.,
                  "AVM2 opcode 0xaa bitwise xor did not execute");
            nsr::Body budgetBody;
            budgetBody.locals = 1;
            budgetBody.code = QByteArray::fromHex("10fcffff");
            bool budgetRejected = false;
            try {
                argumentsInterpreter.run(budgetBody, {}, {}, 8);
            } catch (const std::exception &error) {
                budgetRejected = std::string(error.what()).find("instruction budget") !=
                                 std::string::npos;
            }
            check(budgetRejected, "AVM2 per-method instruction budget did not stop a loop");
            nsr::Body nopBody;
            nopBody.locals = 1;
            nopBody.code = QByteArray::fromHex("02242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(nopBody)) == 42.,
                  "AVM2 nop opcode did not preserve execution");
            nsr::Body debugMetadataBody;
            debugMetadataBody.locals = 1;
            debugMetadataBody.code = QByteArray::fromHex("f08001242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(debugMetadataBody)) == 42.,
                  "AVM2 debugline did not consume its U30 operand");
            debugMetadataBody.code = QByteArray::fromHex("f18001242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(debugMetadataBody)) == 42.,
                  "AVM2 debugfile did not consume its U30 operand");
            nsr::Body breakpointBody;
            breakpointBody.locals = 1;
            breakpointBody.code = QByteArray::fromHex("00242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(breakpointBody)) == 42.,
                  "AVM2 bkpt opcode did not preserve execution");
            nsr::Body breakpointLineBody;
            breakpointLineBody.locals = 1;
            breakpointLineBody.code = QByteArray::fromHex("0101242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(breakpointLineBody)) == 42.,
                  "AVM2 bkptline opcode did not consume its line operand");
            nsr::Body globalScopeBody;
            globalScopeBody.locals = 1;
            globalScopeBody.code = QByteArray::fromHex("6448");
            check(std::holds_alternative<nsr::AvmObjectPtr>(argumentsInterpreter.run(globalScopeBody)),
                  "AVM2 getglobalscope did not return the global object");
            const auto activated = argumentsInterpreter.globalProperty("ACTIVATED");
            check(std::holds_alternative<bool>(activated) && std::get<bool>(activated),
                  "AVM2 compatibility ACTIVATED global was not enabled");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("int"), {-2.75})) == -2. &&
                      nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("uint"), {-1.})) ==
                          4294967295. &&
                      nsr::avmTruthy(nsr::avmCall(argumentsInterpreter.globalProperty("isNaN"),
                                                  {std::numeric_limits<double>::quiet_NaN()})) &&
                      nsr::avmTruthy(nsr::avmCall(argumentsInterpreter.globalProperty("isFinite"), {4.5})),
                  "AVM2 numeric global built-ins were not installed correctly");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseInt"),
                                               {QString("-0x2a")})) == -42.,
                  "AVM2 parseInt hexadecimal parsing failed");
            check(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseInt"),
                                              {QString("101"), 2.})) == 5.,
                  "AVM2 parseInt radix parsing failed");
            check(std::abs(nsr::avmNumber(nsr::avmCall(argumentsInterpreter.globalProperty("parseFloat"),
                                                        {QString("3.25")})) - 3.25) < 1e-12,
                  "AVM2 parseFloat parsing failed");
            nsr::Body namespaceBody;
            namespaceBody.locals = 1;
            namespaceBody.code = QByteArray::fromHex("0600242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(namespaceBody)) == 42.,
                  "AVM2 dxns namespace setup did not continue execution");
            nsr::Body namespaceStackBody;
            namespaceStackBody.locals = 1;
            namespaceStackBody.code = QByteArray::fromHex("240107242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(namespaceStackBody)) == 42.,
                  "AVM2 dxnslate namespace setup did not consume its value");
            nsr::Body killBody;
            killBody.locals = 1;
            killBody.code = QByteArray::fromHex("0800242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(killBody)) == 42.,
                  "AVM2 kill opcode did not continue execution");
            nsr::Body floatLoadBody;
            floatLoadBody.locals = 1;
            floatLoadBody.code = QByteArray::fromHex("240a0a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatLoadBody)) == 0.,
                  "AVM2 lf32x4 domain-memory fallback was not deterministic");
            nsr::Body floatStoreBody;
            floatStoreBody.locals = 1;
            floatStoreBody.code = QByteArray::fromHex("240a240b0b242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatStoreBody)) == 42.,
                  "AVM2 sf32x4 domain-memory fallback did not consume its operands");
            nsr::Body pushFloatBody;
            pushFloatBody.locals = 1;
            pushFloatBody.code = QByteArray::fromHex("2200242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(pushFloatBody)) == 42.,
                  "AVM2 pushfloat fallback did not preserve execution");
            nsr::Body loadByteBody;
            loadByteBody.locals = 1;
            loadByteBody.code = QByteArray::fromHex("240a35242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(loadByteBody)) == 42.,
                  "AVM2 li8 domain-memory fallback did not preserve execution");
            nsr::Body storeShortBody;
            storeShortBody.locals = 1;
            storeShortBody.code = QByteArray::fromHex("240a240b3b242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(storeShortBody)) == 42.,
                  "AVM2 si16 domain-memory fallback did not consume its operands");
            nsr::Body floatScalarLoadBody;
            floatScalarLoadBody.locals = 1;
            floatScalarLoadBody.code = QByteArray::fromHex("240a38242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(floatScalarLoadBody)) == 42.,
                  "AVM2 lf32 domain-memory fallback did not preserve execution");
            nsr::Body doubleScalarLoadBody;
            doubleScalarLoadBody.locals = 1;
            doubleScalarLoadBody.code = QByteArray::fromHex("240a39242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(doubleScalarLoadBody)) == 42.,
                  "AVM2 lf64 domain-memory fallback did not preserve execution");
            nsr::Body scalarStoreBody;
            scalarStoreBody.locals = 1;
            scalarStoreBody.code = QByteArray::fromHex("240a240b3d242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(scalarStoreBody)) == 42.,
                  "AVM2 sf32 domain-memory fallback did not consume its operands");
            nsr::Body decimalBody;
            decimalBody.locals = 1;
            decimalBody.code = QByteArray::fromHex("3300242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(decimalBody)) == 42.,
                  "AVM2 pushdecimal fallback did not preserve execution");
            nsr::Body deleteDescendantsBody;
            deleteDescendantsBody.locals = 1;
            deleteDescendantsBody.code = QByteArray::fromHex("240a5b00242a48");
            check(nsr::avmNumber(argumentsInterpreter.run(deleteDescendantsBody)) == 42.,
                  "AVM2 deldescendants fallback did not preserve execution");
            nsr::Body activationBody;
            activationBody.locals = 1;
            activationBody.code = QByteArray::fromHex("5747");
            check(std::holds_alternative<std::monostate>(argumentsInterpreter.run(activationBody)),
                  "AVM2 newactivation did not create an activation scope");
            auto callbackAbc = abc;
            callbackAbc.bodies.clear();
            nsr::Body callbackCaller;
            callbackCaller.method = 0;
            callbackCaller.locals = 1;
            callbackCaller.code = QByteArray::fromHex("4001410048");
            nsr::Body callbackBody;
            callbackBody.method = 1;
            callbackBody.locals = 2;
            callbackBody.code = QByteArray::fromHex("242a48");
            callbackAbc.bodies = {callbackCaller, callbackBody};
            nsr::Avm2Interpreter callbackInterpreter(callbackAbc);
            check(nsr::avmNumber(callbackInterpreter.run(callbackCaller)) == 42.,
                  "AVM2 newfunction callback did not execute");
            nsr::NativeCompiler callbackJit;
            const auto callbackPlan = callbackJit.compile({callbackAbc});
            check(callbackPlan.interpreted >= 1 && callbackPlan.rejected == 0,
                  "AVM2 newfunction method did not use the interpreter fallback");
            callbackCaller.code = QByteArray::fromHex("40015500410148");
            callbackBody.code = QByteArray::fromHex("d148");
            callbackAbc.bodies = {callbackCaller, callbackBody};
            nsr::Avm2Interpreter objectCallbackInterpreter(callbackAbc);
            const auto objectCallback = objectCallbackInterpreter.run(callbackCaller);
            check(std::holds_alternative<nsr::AvmObjectPtr>(objectCallback),
                  "AVM2 callable fallback did not preserve object arguments/returns");
            nsr::Body handled;
            handled.locals = 1;
            handled.code = QByteArray::fromHex("a0242a48");
            handled.handlers.push_back({0, 1, 1, 0, 0});
            check(nsr::avmNumber(interpreter.run(handled)) == 42.,
                  "AVM2 exception handler did not recover from a runtime error");
            nsr::Body unhandled = handled;
            unhandled.handlers.clear();
            bool uncaught = false;
            try {
                interpreter.run(unhandled);
            } catch (...) {
                uncaught = true;
            }
            check(uncaught, "AVM2 uncaught runtime error was swallowed");
            nsr::Body thrown;
            thrown.locals = 1;
            thrown.code = QByteArray::fromHex("240703242a48");
            thrown.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(thrown)) == 42.,
                  "AVM2 throw opcode did not dispatch to its handler");
            auto typedAbc = abc;
            typedAbc.names.resize(2);
            typedAbc.names[1] = "Number";
            nsr::Avm2Interpreter typedInterpreter(typedAbc);
            auto typedThrow = thrown;
            typedThrow.handlers.clear();
            typedThrow.handlers.push_back({0, 3, 3, 1, 0});
            check(nsr::avmNumber(typedInterpreter.run(typedThrow)) == 42.,
                  "Typed AVM2 exception handler did not match thrown Number");
            typedThrow.handlers[0].type = 2;
            typedAbc.names.push_back("String");
            nsr::Avm2Interpreter mismatchedInterpreter(typedAbc);
            bool mismatchedEscaped = false;
            try {
                mismatchedInterpreter.run(typedThrow);
            } catch (...) {
                mismatchedEscaped = true;
            }
            check(mismatchedEscaped, "Typed AVM2 exception handler caught the wrong type");
            nsr::Body rethrown = thrown;
            rethrown.code = QByteArray::fromHex("240703032a48");
            bool rethrowEscaped = false;
            try {
                interpreter.run(rethrown);
            } catch (...) {
                rethrowEscaped = true;
            }
            check(rethrowEscaped, "AVM2 rethrow was swallowed");
            nsr::Body nestedHandlers;
            nestedHandlers.locals = 1;
            nestedHandlers.code = QByteArray::fromHex("240703242a48241848");
            nestedHandlers.handlers.push_back({0, 4, 6, 0, 0});
            nestedHandlers.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(nestedHandlers)) == 42.,
                  "Nested AVM2 handler did not select the innermost range");
            nsr::Body cleanupHandler;
            cleanupHandler.locals = 2;
            cleanupHandler.code = QByteArray::fromHex("24070324016301240148");
            cleanupHandler.handlers.push_back({0, 3, 3, 0, 0});
            check(nsr::avmNumber(interpreter.run(cleanupHandler)) == 1.,
                  "AVM2 cleanup handler did not preserve final state");
            nsr::Body cleanupRethrow = cleanupHandler;
            cleanupRethrow.code = QByteArray::fromHex("2407032401630124010348");
            bool cleanupRethrew = false;
            try {
                interpreter.run(cleanupRethrow);
            } catch (...) {
                cleanupRethrew = true;
            }
            check(cleanupRethrew, "AVM2 cleanup handler failed to rethrow");
            auto object = std::make_shared<nsr::AvmObject>();
            object->set("score", 42.);
            check(object->contains("score") && nsr::avmNumber(object->get("score")) == 42.,
                  "AVM2 object property storage failed");
            auto namespaceAbc = abc;
            namespaceAbc.names.resize(2);
            namespaceAbc.names[1] = "game::score";
            nsr::Body namespaceGet;
            namespaceGet.locals = 2;
            namespaceGet.code = QByteArray::fromHex("d1660148");
            nsr::Avm2Interpreter namespaceInterpreter(namespaceAbc);
            check(nsr::avmNumber(namespaceInterpreter.run(namespaceGet, {object})) == 42.,
                  "Qualified AVM2 property lookup failed");
            nsr::Body namespaceSet = namespaceGet;
            namespaceSet.code = QByteArray::fromHex("d124096101d1660148");
            check(nsr::avmNumber(namespaceInterpreter.run(namespaceSet, {object})) == 9. &&
                      nsr::avmNumber(object->get("score")) == 9.,
                  "Qualified AVM2 property assignment failed");
            int eventCount = 0;
            object->addEventListener("mouseDown", [&eventCount](const std::vector<double> &values) {
                if (values.size() == 3 && values[0] == 12. && values[1] == 7. && values[2] == 1.)
                    ++eventCount;
                return 0.;
            });
            check(object->dispatchEvent("mouseDown", {12., 7., 1.}) == 1 && eventCount == 1,
                  "AVM2 event listener dispatch failed");
            int recursiveEvents = 0;
            object->addEventListener("recursive", [&object, &recursiveEvents](const std::vector<double> &) {
                ++recursiveEvents;
                object->dispatchEvent("recursive");
                return 0.;
            });
            object->dispatchEvent("recursive");
            check(recursiveEvents == 256,
                  "Recursive event dispatch did not stop at the bounded depth");
            auto parent = std::make_shared<nsr::AvmObject>();
            auto child = std::make_shared<nsr::AvmObject>();
            QStringList eventOrder;
            int lifecycleEvents = 0;
            child->addEventListener("added", [&lifecycleEvents](const std::vector<double> &) {
                ++lifecycleEvents;
                return 0.;
            });
            child->addEventListener("removed", [&lifecycleEvents](const std::vector<double> &) {
                ++lifecycleEvents;
                return 0.;
            });
            parent->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "parent";
                return 0.;
            });
            child->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "child-1";
                return 0.;
            });
            child->addEventListener("change", [&eventOrder](const std::vector<double> &) {
                eventOrder << "child-2";
                return 0.;
            });
            auto duplicateListener = [&eventOrder](const std::vector<double> &) {
                eventOrder << "duplicate";
                return 0.;
            };
            child->addEventListener("duplicate", duplicateListener);
            child->addEventListener("duplicate", duplicateListener);
            check(child->dispatchEvent("duplicate") == 2 &&
                      eventOrder == QStringList{"duplicate", "duplicate"},
                  "Duplicate listener registration behavior changed unexpectedly");
            eventOrder.clear();
            parent->addChild(child);
            check(lifecycleEvents == 1, "Display child added lifecycle event failed");
            check(child->dispatchEvent("change") == 3 &&
                      eventOrder == QStringList{"child-1", "child-2", "parent"},
                  "AVM2 event bubbling or listener order failed");
            eventOrder.clear();
            check(child->dispatchEvent("change", {}, true) == 3 &&
                      eventOrder == QStringList{"parent", "child-1", "child-2"},
                  "AVM2 event capture order failed");
            parent->removeEventListener("change");
            eventOrder.clear();
            check(child->dispatchEvent("change") == 2 &&
                      eventOrder == QStringList{"child-1", "child-2"},
                  "AVM2 listener removal failed");
            check(!parent->hasEventListener("change"), "Event listener presence tracking failed");
            parent->set("name", QString("root"));
            child->set("x", 17.);
            parent->set("metadata", child);
            const auto displaySnapshot = parent->snapshot();
            auto restoredParent = std::make_shared<nsr::AvmObject>();
            auto restoredChild = std::make_shared<nsr::AvmObject>();
            restoredParent->addChild(restoredChild);
            restoredParent->restoreSnapshot(displaySnapshot);
            check(nsr::avmString(restoredParent->get("name")) == "root" &&
                      nsr::avmNumber(restoredChild->get("x")) == 17. &&
                      std::get<nsr::AvmObjectPtr>(restoredParent->get("metadata")) != nullptr &&
                      nsr::avmNumber(std::get<nsr::AvmObjectPtr>(restoredParent->get("metadata"))
                                         ->get("x")) == 17.,
                  "Display tree snapshot did not restore nested properties");
            auto secondChild = std::make_shared<nsr::AvmObject>();
            parent->addChildAt(secondChild, 0);
            check(parent->childAt(0) == secondChild && parent->childIndex(child) == 1,
                  "Display child insertion or index lookup failed");
            parent->swapChildren(child, secondChild);
            check(parent->childAt(0) == child, "Display child swap failed");
            check(parent->removeChildAt(0) == child && parent->childCount() == 1,
                  "Display child removal failed");
            check(lifecycleEvents == 2, "Display child removed lifecycle event failed");
            parent->removeChildren();
            check(parent->childCount() == 0 &&
                      std::holds_alternative<std::monostate>(secondChild->get("parent")),
                  "Display removeChildren failed");
            object->set("add", nsr::AvmFunction([](const std::vector<double> &values) {
                            return values.size() == 2 ? values[0] + values[1] : -1.;
                        }));
            check(nsr::avmNumber(nsr::avmCall(object->get("add"), {2., 3.})) == 5.,
                  "AVM2 function property dispatch failed");
            auto dispatchAbc = abc;
            auto dispatch = dispatchAbc.bodies[1];
            dispatch.locals = 2;
            dispatch.code = QByteArray::fromHex("d12402240346010248");
            dispatchAbc.names.resize(2);
            dispatchAbc.names[1] = "add";
            nsr::Avm2Interpreter dispatcher(dispatchAbc);
            check(nsr::avmNumber(dispatcher.run(dispatch, {object})) == 5.,
                  "AVM2 callproperty opcode failed");
            dispatch.code = QByteArray::fromHex("d1240224034c010248");
            check(nsr::avmNumber(dispatcher.run(dispatch, {object})) == 5.,
                  "AVM2 callproplex opcode failed");
            auto mathAbc = abc;
            mathAbc.names.resize(3);
            mathAbc.names[1] = "Math";
            mathAbc.names[2] = "sqrt";
            auto mathBody = mathAbc.bodies[1];
            mathBody.locals = 1;
            mathBody.code = QByteArray::fromHex("6001240946020148");
            nsr::Avm2Interpreter mathInterpreter(mathAbc);
            check(nsr::avmNumber(mathInterpreter.run(mathBody)) == 3.,
                  "AVM2 Math builtin dispatch failed");
            const auto mathObject = std::get<nsr::AvmObjectPtr>(mathInterpreter.globalProperty("Math"));
            check(std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("atan"), {1.})) -
                              std::atan(1.)) < 1e-12 &&
                      std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("asin"), {.5})) -
                              std::asin(.5)) < 1e-12 &&
                      std::abs(nsr::avmNumber(nsr::avmCall(mathObject->get("acos"), {.5})) -
                              std::acos(.5)) < 1e-12 &&
                      nsr::avmNumber(nsr::avmCall(mathObject->get("log10"), {100.})) == 2.,
                  "AVM2 extended Math built-ins were not installed correctly");
            auto randomAbc = abc;
            randomAbc.names.resize(3);
            randomAbc.names[1] = "Math";
            randomAbc.names[2] = "random";
            auto randomBody = mathBody;
            randomBody.code = QByteArray::fromHex("600146020048");
            nsr::Avm2Interpreter randomInterpreter(randomAbc);
            const auto randomA = nsr::avmNumber(randomInterpreter.run(randomBody));
            const auto randomState = randomInterpreter.snapshot();
            const auto randomB = nsr::avmNumber(randomInterpreter.run(randomBody));
            randomInterpreter.restoreSnapshot(randomState);
            check(randomA != randomB &&
                      nsr::avmNumber(randomInterpreter.run(randomBody)) == randomB,
                  "Deterministic Math.random state did not restore");
            nsr::ClassInfo baseInfo;
            baseInfo.name = "Base";
            nsr::ClassInfo childInfo;
            childInfo.name = "Child";
            childInfo.interfaces = {"ISelectable"};
            auto base = std::make_shared<nsr::AvmClass>(baseInfo);
            auto childClass = std::make_shared<nsr::AvmClass>(childInfo, base);
            auto instance = childClass->construct();
            check(childClass->inherits("Child") && childClass->inherits("Base") &&
                      childClass->inherits("ISelectable") && instance->type() == childClass,
                  "AVM2 class inheritance model failed");
            auto classAbc = abc;
            classAbc.names.resize(2);
            classAbc.names[1] = "Thing";
            nsr::ClassInfo thingInfo;
            thingInfo.name = "Thing";
            thingInfo.instanceInitializer = 1;
            classAbc.classInfo = {thingInfo};
            auto classBody = classAbc.bodies[1];
            classBody.locals = 1;
            classBody.code = QByteArray::fromHex("644a010048");
            classAbc.bodies[1].locals = 1;
            classAbc.bodies[1].code = QByteArray::fromHex("d0242a610147");
            nsr::Avm2Interpreter classInterpreter(classAbc);
            auto instanceValue = classInterpreter.run(classBody);
            auto constructed = std::get<nsr::AvmObjectPtr>(instanceValue);
            check(constructed != nullptr && nsr::avmNumber(constructed->get("Thing")) == 42.,
                  "AVM2 constructprop failed");
            check(constructed->contains("addEventListener") &&
                      constructed->contains("dispatchEvent") &&
                      constructed->contains("hasEventListener"),
                  "AVM2 constructed instances did not expose EventDispatcher methods");
            nsr::Abc superConstructorAbc;
            superConstructorAbc.names = {QString(), "fromGrandparent", "fromParent"};
            nsr::ClassInfo grandparentInfo;
            grandparentInfo.name = "Grandparent";
            grandparentInfo.base = "flash.display::Sprite";
            grandparentInfo.instanceInitializer = 0;
            grandparentInfo.classInitializer = 3;
            nsr::ClassInfo parentInfo;
            parentInfo.name = "Parent";
            parentInfo.base = "Grandparent";
            parentInfo.instanceInitializer = 1;
            parentInfo.classInitializer = 4;
            nsr::ClassInfo derivedInfo;
            derivedInfo.name = "Derived";
            derivedInfo.base = "Parent";
            derivedInfo.instanceInitializer = 2;
            derivedInfo.classInitializer = 5;
            superConstructorAbc.classInfo = {grandparentInfo, parentInfo, derivedInfo};
            nsr::Body grandparentInitializer;
            grandparentInitializer.method = 0;
            grandparentInitializer.locals = 1;
            grandparentInitializer.code = QByteArray::fromHex("d0242a610147");
            nsr::Body parentInitializer;
            parentInitializer.method = 1;
            parentInitializer.locals = 1;
            parentInitializer.code = QByteArray::fromHex("d04900d0242b610247");
            nsr::Body derivedInitializer;
            derivedInitializer.method = 2;
            derivedInitializer.locals = 1;
            derivedInitializer.code = QByteArray::fromHex("d0490047");
            superConstructorAbc.bodies = {
                grandparentInitializer, parentInitializer, derivedInitializer};
            nsr::Avm2Interpreter superConstructorInterpreter(superConstructorAbc);
            nsr::Body initializeSuperRuntime;
            initializeSuperRuntime.locals = 1;
            initializeSuperRuntime.code = QByteArray::fromHex("47");
            superConstructorInterpreter.run(initializeSuperRuntime);
            const auto derived = superConstructorInterpreter.instantiateClass("Derived");
            check(derived && nsr::avmNumber(derived->get("fromGrandparent")) == 42. &&
                      nsr::avmNumber(derived->get("fromParent")) == 43.,
                  "AVM2 constructsuper did not run each superclass initializer once");
            const auto chainMovie = nsr::Movie::load(dir + "/constructsuper-chain-demo.swf");
            check(chainMovie && chainMovie->abc.size() == 1,
                  "Generated constructsuper chain SWF did not load its ABC");
            nsr::Avm2Interpreter fixtureSuperInterpreter(chainMovie->abc.front());
            fixtureSuperInterpreter.run(chainMovie->abc.front().bodies.at(4));
            const auto fixtureDerived = fixtureSuperInterpreter.instantiateClass("Derived");
            check(fixtureDerived &&
                      nsr::avmNumber(fixtureDerived->get("fromGrandparent")) == 42. &&
                      nsr::avmNumber(fixtureDerived->get("fromParent")) == 43.,
                  "SWF-backed three-level constructsuper chain did not initialize all classes");
            const auto overrideMovie = nsr::Movie::load(dir + "/trait-override-demo.swf");
            check(overrideMovie && overrideMovie->abc.size() == 1 &&
                      overrideMovie->abc.front().classInfo.size() == 2,
                  "Generated trait override SWF did not load its classes");
            nsr::Avm2Interpreter overrideInterpreter(overrideMovie->abc.front());
            overrideInterpreter.run(overrideMovie->abc.front().bodies.at(6));
            const auto baseScreen = overrideInterpreter.instantiateClass("BaseScreen");
            const auto derivedScreen = overrideInterpreter.instantiateClass("DerivedScreen");
            const auto baseStart = baseScreen
                                       ? nsr::avmNumber(nsr::avmCall(baseScreen->get("Start"), {}))
                                       : -1.;
            const auto derivedStart = derivedScreen
                                          ? nsr::avmNumber(nsr::avmCall(derivedScreen->get("Start"), {}))
                                          : -1.;
            const auto overrideFailure =
                "Derived AVM2 method trait did not override the inherited method (base=" +
                std::to_string(baseStart) + ", derived=" + std::to_string(derivedStart) + ")";
            check(baseScreen && derivedScreen &&
                      baseStart == 42. && derivedStart == 84.,
                  overrideFailure.c_str());
            auto underscoredClassAbc = classAbc;
            underscoredClassAbc.names[1] = "_-fX";
            underscoredClassAbc.classInfo[0].name = "_-fX";
            underscoredClassAbc.bodies[1].code = QByteArray::fromHex("d0242a610147");
            nsr::Avm2Interpreter underscoredClassInterpreter(underscoredClassAbc);
            nsr::Body underscoredConstruct;
            underscoredConstruct.locals = 1;
            underscoredConstruct.code = QByteArray::fromHex("644a010048");
            const auto underscoredValue = underscoredClassInterpreter.run(underscoredConstruct);
            const auto underscoredInstance = std::get_if<nsr::AvmObjectPtr>(&underscoredValue);
            check(underscoredInstance && *underscoredInstance && (*underscoredInstance)->type() &&
                      (*underscoredInstance)->type()->metadata().name == "_-fX" &&
                      nsr::avmNumber((*underscoredInstance)->get("_-fX")) == 42.,
                  "AVM2 constructprop altered an unqualified underscore-prefixed class name");
            auto spriteClassAbc = abc;
            nsr::ClassInfo spriteLayerInfo;
            spriteLayerInfo.name = "SpriteLayer3";
            spriteLayerInfo.base = "flash.display::Sprite";
            spriteLayerInfo.instanceInitializer = 1;
            spriteClassAbc.classInfo = {spriteLayerInfo};
            spriteClassAbc.bodies[1].code = QByteArray::fromHex("47");
            nsr::Avm2Interpreter spriteClassInterpreter(spriteClassAbc);
            nsr::Body initializeSpriteRuntime;
            initializeSpriteRuntime.locals = 1;
            initializeSpriteRuntime.code = QByteArray::fromHex("47");
            spriteClassInterpreter.run(initializeSpriteRuntime);
            const auto spriteLayer = spriteClassInterpreter.instantiateClass("SpriteLayer3");
            check(spriteLayer && nsr::avmNumber(spriteLayer->get("x")) == 0. &&
                      nsr::avmNumber(spriteLayer->get("y")) == 0. &&
                      nsr::avmNumber(spriteLayer->get("scaleX")) == 1. &&
                      nsr::avmNumber(spriteLayer->get("scaleY")) == 1.,
                  "AVM2 Sprite-derived instances did not receive finite display transforms");
            auto geometryAbc = abc;
            geometryAbc.names.resize(3);
            geometryAbc.names[1] = "flash.geom::Point";
            geometryAbc.names[2] = "flash.geom::Rectangle";
            nsr::Avm2Interpreter geometryInterpreter(geometryAbc);
            nsr::Body pointBody;
            pointBody.locals = 1;
            pointBody.code = QByteArray::fromHex("64240324054a010248");
            auto point = std::get<nsr::AvmObjectPtr>(geometryInterpreter.run(pointBody));
            check(point && nsr::avmNumber(point->get("x")) == 3. &&
                      nsr::avmNumber(point->get("y")) == 5.,
                  "Point builtin construction failed");
            check(std::abs(nsr::avmNumber(nsr::avmCall(point->get("length"), {})) - std::sqrt(34.)) <
                      .001,
                  "Point length method failed");
            nsr::avmCall(point->get("offset"), {2., -1.});
            check(nsr::avmNumber(point->get("x")) == 5. && nsr::avmNumber(point->get("y")) == 4.,
                  "Point offset method failed");
            nsr::Body rectangleBody;
            rectangleBody.locals = 1;
            rectangleBody.code = QByteArray::fromHex("6424012402240324044a020448");
            auto rectangle = std::get<nsr::AvmObjectPtr>(geometryInterpreter.run(rectangleBody));
            check(rectangle && nsr::avmNumber(rectangle->get("x")) == 1. &&
                      nsr::avmNumber(rectangle->get("y")) == 2. &&
                      nsr::avmNumber(rectangle->get("width")) == 3. &&
                      nsr::avmNumber(rectangle->get("height")) == 4.,
                  "Rectangle builtin construction failed");
            check(nsr::avmTruthy(nsr::avmCall(rectangle->get("contains"), {2., 3.})) &&
                      !nsr::avmTruthy(nsr::avmCall(rectangle->get("contains"), {4., 3.})),
                  "Rectangle contains method failed");
            nsr::avmCall(rectangle->get("inflate"), {1., 2.});
            check(nsr::avmNumber(rectangle->get("x")) == 0. &&
                      nsr::avmNumber(rectangle->get("height")) == 8.,
                  "Rectangle inflate method failed");
            auto eventAbc = abc;
            eventAbc.names.resize(2);
            eventAbc.names[1] = "flash.events::Event";
            eventAbc.strings = {QString(), QString("click")};
            nsr::Avm2Interpreter eventInterpreter(eventAbc);
            nsr::Body eventBody;
            eventBody.locals = 1;
            eventBody.code = QByteArray::fromHex("642c0126264a010348");
            auto eventObject = std::get<nsr::AvmObjectPtr>(eventInterpreter.run(eventBody));
            check(!std::holds_alternative<std::monostate>(eventInterpreter.globalProperty("addEventListener")),
                  "AVM2 global EventDispatcher methods were not installed");
            auto startupAbc = eventAbc;
            startupAbc.names = {QString("mouseDown"), QString("addEventListener"), QString("hit")};
            startupAbc.strings = {QString(), QString("mouseDown")};
            startupAbc.methods.resize(2);
            startupAbc.methods[0].result = 0;
            startupAbc.methods[1].result = 0;
            startupAbc.methods[1].params = {0};
            nsr::Body startupInit;
            startupInit.method = 0;
            startupInit.locals = 1;
            startupInit.maxStack = 3;
            startupInit.code = QByteArray::fromHex("d02c01400146010247");
            nsr::Body startupCallback;
            startupCallback.method = 1;
            startupCallback.locals = 2;
            startupCallback.maxStack = 1;
            startupCallback.code = QByteArray::fromHex("d0242a610247");
            startupAbc.bodies = {startupInit, startupCallback};
            nsr::Avm2Interpreter startupInterpreter(startupAbc);
            startupInterpreter.run(startupInit);
            auto timelineTarget = startupInterpreter.instantiateClass("MovieClip");
            bool timelineEnterFrame = false;
            timelineTarget->set("__timelineOwner", 1.);
            timelineTarget->set("__timelinePlaced", false);
            timelineTarget->addEventListener("enterFrame", [&timelineEnterFrame](const std::vector<double> &) {
                timelineEnterFrame = true;
                return 0.;
            });
            check(startupInterpreter.dispatchGlobalEvent("enterFrame", {1.}) == 0 &&
                      !timelineEnterFrame,
                  "Offstage timeline instance received ENTER_FRAME");
            timelineTarget->set("__timelinePlaced", true);
            check(startupInterpreter.dispatchGlobalEvent("enterFrame", {2.}) == 1 &&
                      timelineEnterFrame,
                  "Onstage timeline instance did not receive ENTER_FRAME");
            auto stageRoot = std::make_shared<nsr::AvmObject>();
            stageRoot->set("isStage", true);
            stageRoot->setOnStage(true, stageRoot);
            auto displayRoot = std::make_shared<nsr::AvmObject>();
            int rootStageEntries = 0;
            displayRoot->addEventListener("addedToStage", [&rootStageEntries](const std::vector<double> &) {
                ++rootStageEntries;
                return 0.;
            });
            stageRoot->addChild(displayRoot);
            auto delayedClip = std::make_shared<nsr::AvmObject>();
            delayedClip->set("__timelineOwner", 2.);
            delayedClip->set("__timelinePlaced", false);
            int childStageEntries = 0;
            int childStageRemovals = 0;
            delayedClip->addEventListener("addedToStage", [&childStageEntries](const std::vector<double> &) {
                ++childStageEntries;
                return 0.;
            });
            delayedClip->addEventListener("removedFromStage", [&childStageRemovals](const std::vector<double> &) {
                ++childStageRemovals;
                return 0.;
            });
            displayRoot->addChild(delayedClip);
            check(rootStageEntries == 1 && childStageEntries == 0 && !delayedClip->onStage(),
                  "Offstage timeline child received stage membership on attachment");
            delayedClip->set("__timelinePlaced", true);
            delayedClip->setOnStage(displayRoot->onStage(), stageRoot);
            check(childStageEntries == 1 && delayedClip->onStage() &&
                      std::get<nsr::AvmObjectPtr>(delayedClip->get("stage")) == stageRoot,
                  "Timeline child entering the active display list missed addedToStage");
            delayedClip->set("__timelinePlaced", false);
            delayedClip->setOnStage(false);
            check(childStageRemovals == 1 && !delayedClip->onStage(),
                  "Timeline child leaving the active display list missed removedFromStage");
            check(startupInterpreter.dispatchGlobalEvent("mouseDown", {100., 100.}) == 1 &&
                      nsr::avmNumber(startupInterpreter.globalProperty("hit")) == 42.,
                  "AVM2 startup listener did not receive global pointer input");
            startupAbc.names[0] = "UnknownDisplayTarget";
            nsr::Avm2Interpreter placeholderInterpreter(startupAbc);
            auto placeholderInit = startupInit;
            placeholderInit.code = QByteArray::fromHex("60002c01400146010247");
            placeholderInterpreter.run(placeholderInit);
            const auto placeholderValue =
                placeholderInterpreter.globalProperty("UnknownDisplayTarget");
            const auto placeholder = std::get_if<nsr::AvmObjectPtr>(&placeholderValue);
            check(placeholder && *placeholder && (*placeholder)->contains("addEventListener") &&
                      (*placeholder)->dispatchEvent("mouseDown", {100., 100.}) == 1 &&
                      nsr::avmNumber(placeholderInterpreter.globalProperty("hit")) == 42.,
                  "Unresolved AVM2 display target did not retain EventDispatcher behavior");
            nsr::avmCall(eventObject->get("preventDefault"), {});
            nsr::avmCall(eventObject->get("stopPropagation"), {});
            check(nsr::avmString(eventObject->get("type")) == "click" &&
                      nsr::avmTruthy(eventObject->get("bubbles")) &&
                      nsr::avmTruthy(eventObject->get("defaultPrevented")) &&
                      nsr::avmTruthy(eventObject->get("propagationStopped")),
                  "Event builtin construction failed");
            auto stringAbc = abc;
            stringAbc.names.resize(2);
            stringAbc.names[1] = "trim";
            stringAbc.strings = {QString(), QString("  Bubble Tanks  ")};
            nsr::Avm2Interpreter stringInterpreter(stringAbc);
            nsr::Body stringBody;
            stringBody.locals = 1;
            stringBody.code = QByteArray::fromHex("2c0146010048");
            check(nsr::avmString(stringInterpreter.run(stringBody)) == "Bubble Tanks",
                  "String trim method failed");
            auto stringBuiltins = abc;
            stringBuiltins.names.resize(2);
            stringBuiltins.names[1] = "concat";
            stringBuiltins.strings = {QString(), QString("Bubble"), QString(" Tanks")};
            nsr::Avm2Interpreter stringBuiltinInterpreter(stringBuiltins);
            nsr::Body concatBody;
            concatBody.locals = 1;
            // "Bubble".concat(" Tanks")
            concatBody.code = QByteArray::fromHex("2c012c0246010148");
            check(nsr::avmString(stringBuiltinInterpreter.run(concatBody)) == "Bubble Tanks",
                  "String concat method failed");
            auto startsWith = stringBuiltins;
            startsWith.names[1] = "startsWith";
            nsr::Avm2Interpreter startsWithInterpreter(startsWith);
            nsr::Body startsWithBody;
            startsWithBody.locals = 1;
            startsWithBody.code = QByteArray::fromHex("2c012c0146010148");
            check(nsr::avmTruthy(startsWithInterpreter.run(startsWithBody)),
                  "String startsWith method failed");
            auto array = std::make_shared<nsr::AvmObject>();
            array->set("length", 3.);
            array->set("0", 1.);
            array->set("1", 2.);
            array->set("2", 3.);
            auto arrayAbc = abc;
            arrayAbc.names.resize(2);
            arrayAbc.names[1] = "map";
            nsr::Avm2Interpreter arrayInterpreter(arrayAbc);
            nsr::Body arrayBody;
            arrayBody.locals = 3;
            arrayBody.code = QByteArray::fromHex("d1d246010148");
            auto doubled = nsr::AvmFunction([](const std::vector<double> &values) {
                return values.empty() ? 0. : values.front() * 2.;
            });
            auto mapped = std::get<nsr::AvmObjectPtr>(
                arrayInterpreter.run(arrayBody, {array, doubled}));
            check(mapped && nsr::avmNumber(mapped->get("length")) == 3. &&
                      nsr::avmNumber(mapped->get("1")) == 4.,
                  "Array map callback method failed");
            auto reduceAbc = abc;
            reduceAbc.names.resize(2);
            reduceAbc.names[1] = "reduce";
            nsr::Avm2Interpreter reduceInterpreter(reduceAbc);
            nsr::Body reduceBody;
            reduceBody.locals = 4;
            reduceBody.code = QByteArray::fromHex("d1d2d346010248");
            auto sum = nsr::AvmFunction([](const std::vector<double> &values) {
                return values.size() < 2 ? 0. : values[0] + values[1];
            });
            check(nsr::avmNumber(reduceInterpreter.run(reduceBody, {array, sum, 0.})) == 6.,
                  "Array reduce callback method failed");
            auto lastIndexAbc = abc;
            lastIndexAbc.names.resize(2);
            lastIndexAbc.names[1] = "lastIndexOf";
            nsr::Avm2Interpreter lastIndexInterpreter(lastIndexAbc);
            nsr::Body lastIndexBody;
            lastIndexBody.locals = 3;
            lastIndexBody.code = QByteArray::fromHex("d1d246010148");
            check(nsr::avmNumber(lastIndexInterpreter.run(lastIndexBody, {array, 2.})) == 1.,
                  "Array lastIndexOf method failed");
            auto concatAbc = abc;
            concatAbc.names.resize(2);
            concatAbc.names[1] = "concat";
            nsr::Avm2Interpreter concatInterpreter(concatAbc);
            nsr::Body concatArrayBody;
            concatArrayBody.locals = 3;
            concatArrayBody.code = QByteArray::fromHex("d1d246010148");
            auto nestedArray = std::make_shared<nsr::AvmObject>();
            nestedArray->set("0", 4.);
            nestedArray->set("length", 1.);
            const auto concatenated = std::get<nsr::AvmObjectPtr>(
                concatInterpreter.run(concatArrayBody, {array, nestedArray}));
            check(concatenated && nsr::avmNumber(concatenated->get("length")) == 4. &&
                      nsr::avmNumber(concatenated->get("3")) == 4.,
                  "Array concat did not flatten array arguments");
            auto textAbc = abc;
            textAbc.names.resize(2);
            textAbc.names[1] = "flash.text::TextField";
            nsr::Avm2Interpreter textInterpreter(textAbc);
            nsr::Body textBody;
            textBody.locals = 1;
            textBody.code = QByteArray::fromHex("644a010048");
            auto textField = std::get<nsr::AvmObjectPtr>(textInterpreter.run(textBody));
            textField->set("text", QString("Bubble Tanks"));
            textField->set("maxChars", 5.);
            textField->set("restrict", QString("BubbleTanks "));
            textField->set("displayAsPassword", true);
            textField->set("text", QString("Bubble Tanks!"));
            check(nsr::avmString(textField->get("text")) == "Bubbl" &&
                      nsr::avmString(textField->get("displayText")) == "*****",
                  "TextField editing restrictions failed");
            textField->set("displayAsPassword", false);
            textField->set("maxChars", 0.);
            textField->set("restrict", std::monostate{});
            textField->set("text", QString("Bubble Tanks"));
            nsr::avmCall(textField->get("setFocus"), {});
            check(nsr::avmTruthy(textField->get("focused")), "TextField focus failed");
            textField->set("text", QString("Bubble Tanks"));
            check(nsr::avmNumber(textField->get("textWidth")) == 96. &&
                      nsr::avmNumber(textField->get("textHeight")) == 16.,
                  "TextField metrics failed");
            nsr::avmCall(textField->get("render"), {});
            check(nsr::avmTruthy(textField->get("rendered")) &&
                      nsr::avmString(textField->get("renderedText")) == "Bubble Tanks",
                  "TextField rendering state failed");
            nsr::avmCall(textField->get("setSelection"), {1., 6.});
            check(nsr::avmString(textField->get("text")) == "Bubble Tanks" &&
                      textField->contains("appendText") && textField->contains("setTextFormat") &&
                      textField->contains("defaultTextFormat") &&
                      textField->contains("replaceSelectedText") &&
                      nsr::avmNumber(nsr::avmCall(textField->get("getLineLength"), {0.})) == 12. &&
                      nsr::avmNumber(textField->get("selectionEndIndex")) == 6.,
                  "TextField builtin construction failed");
            textAbc.names[1] = "flash.text::TextFormat";
            nsr::Avm2Interpreter textFormatInterpreter(textAbc);
            auto textFormat = std::get<nsr::AvmObjectPtr>(textFormatInterpreter.run(textBody));
            check(nsr::avmNumber(textFormat->get("size")) == 12. &&
                      nsr::avmString(textFormat->get("align")) == "left" &&
                      nsr::avmNumber(textFormat->get("leading")) == 0.,
                  "TextFormat builtin construction failed");
            textAbc.names[1] = "flash.display::SimpleButton";
            nsr::Avm2Interpreter buttonInterpreter(textAbc);
            auto button = std::get<nsr::AvmObjectPtr>(buttonInterpreter.run(textBody));
            int buttonEvents = 0;
            button->addEventListener("mouseDown", nsr::AvmFunction([&buttonEvents](const std::vector<double> &) {
                ++buttonEvents;
                return 0.;
            }));
            button->set("enabled", false);
            nsr::avmCall(button->get("setState"), {2.});
            check(!nsr::avmTruthy(button->get("enabled")) && button->contains("hitTestState") &&
                      button->contains("useHandCursor") && nsr::avmString(button->get("state")) == "down",
                  "SimpleButton builtin construction failed");
            check(buttonEvents == 1, "SimpleButton state event failed");
            nsr::avmCall(button->get("requestFocus"), {});
            check(nsr::avmTruthy(button->get("focused")), "SimpleButton focus failed");
            nsr::avmCall(button->get("clearFocus"), {});
            check(!nsr::avmTruthy(button->get("focused")), "SimpleButton focus clear failed");
            textAbc.names[1] = "flash.media::SoundTransform";
            nsr::Avm2Interpreter soundTransformInterpreter(textAbc);
            auto soundTransform =
                std::get<nsr::AvmObjectPtr>(soundTransformInterpreter.run(textBody));
            soundTransform->set("volume", .5);
            check(nsr::avmNumber(soundTransform->get("volume")) == .5 &&
                      nsr::avmNumber(soundTransform->get("pan")) == 0.,
                  "SoundTransform builtin construction failed");
            textAbc.names[1] = "flash.utils::Dictionary";
            nsr::Avm2Interpreter dictionaryInterpreter(textAbc);
            auto dictionary = std::get<nsr::AvmObjectPtr>(dictionaryInterpreter.run(textBody));
            dictionary->set("answer", 42.);
            check(nsr::avmNumber(dictionary->get("answer")) == 42. &&
                      !nsr::avmTruthy(dictionary->get("weakKeys")),
                  "Dictionary builtin construction failed");
            nsr::avmCall(dictionary->get("setKey"), {7., 99.});
            check(nsr::avmNumber(nsr::avmCall(dictionary->get("getKey"), {7.})) == 99.,
                  "Dictionary primitive key lookup failed");
            nsr::avmCall(dictionary->get("removeKey"), {7.});
            auto keyObject = std::make_shared<nsr::AvmObject>();
            dictionary->setDictionaryValue(keyObject, 123.);
            check(dictionary->containsDictionaryValue(keyObject) &&
                      nsr::avmNumber(dictionary->dictionaryValue(keyObject)) == 123.,
                  "Dictionary object identity key lookup failed");
            auto sameShapeDifferentObject = std::make_shared<nsr::AvmObject>();
            check(!dictionary->containsDictionaryValue(sameShapeDifferentObject),
                  "Dictionary object keys were compared by value");
            dictionary->removeDictionaryValue(keyObject);
            check(!dictionary->containsDictionaryValue(keyObject),
                  "Dictionary object identity key removal failed");
            textAbc.names[1] = "Date";
            nsr::Avm2Interpreter dateInterpreter(textAbc);
            auto date = std::get<nsr::AvmObjectPtr>(dateInterpreter.run(textBody));
            const auto timestamp = nsr::avmNumber(nsr::avmCall(date->get("getTime"), {}));
            check(timestamp > 0. && nsr::avmNumber(nsr::avmCall(date->get("valueOf"), {})) == timestamp,
                  "Date builtin construction failed");
            textAbc.names[1] = "flash.filters::GlowFilter";
            nsr::Avm2Interpreter filterInterpreter(textAbc);
            auto glow = std::get<nsr::AvmObjectPtr>(filterInterpreter.run(textBody));
            check(nsr::avmNumber(glow->get("blurX")) == 6. &&
                      !nsr::avmTruthy(glow->get("knockout")),
                  "GlowFilter builtin construction failed");
            textAbc.names[1] = "flash.filters::DropShadowFilter";
            nsr::Avm2Interpreter shadowInterpreter(textAbc);
            auto shadow = std::get<nsr::AvmObjectPtr>(shadowInterpreter.run(textBody));
            check(nsr::avmNumber(shadow->get("distance")) == 4. &&
                      nsr::avmNumber(shadow->get("angle")) == 45.,
                  "DropShadowFilter builtin construction failed");
            auto timerAbc = abc;
            timerAbc.names.resize(2);
            timerAbc.names[1] = "flash.utils::Timer";
            nsr::Avm2Interpreter timerInterpreter(timerAbc);
            nsr::Body timerBody;
            timerBody.locals = 1;
            timerBody.code = QByteArray::fromHex("644a010048");
            auto timer = std::get<nsr::AvmObjectPtr>(timerInterpreter.run(timerBody));
            check(timer && timer->contains("start") && timer->contains("stop") &&
                      nsr::avmNumber(timer->get("currentCount")) == 0.,
                  "Timer builtin construction failed");
            timer->set("delay", 10.);
            timer->set("repeatCount", 2.);
            int timerEvents = 0;
            timer->addEventListener("timer", [&timerEvents](const std::vector<double> &) {
                ++timerEvents;
                return 0.;
            });
            nsr::avmCall(timer->get("start"), {});
            check(timerInterpreter.snapshot().value("timers").toArray().size() == 1,
                  "AVM2 timer metadata was not included in the runtime snapshot");
            timerInterpreter.queueGlobalEvent("queuedTest", {7.});
            const auto queuedState = timerInterpreter.snapshot();
            check(queuedState.value("pendingEvents").toArray().size() == 1,
                  "Pending AVM2 event was not serialized");
            timerInterpreter.restoreSnapshot(queuedState);
            timerInterpreter.advanceTimers(0.);
            check(timerInterpreter.snapshot().value("pendingEvents").toArray().isEmpty(),
                  "Restored pending AVM2 event was not drained");
            timerInterpreter.advanceTimers(.011);
            check(timerEvents == 1 && nsr::avmNumber(timer->get("currentCount")) == 1. &&
                      nsr::avmTruthy(timer->get("running")),
                  "Timer dispatch behavior failed");
            nsr::avmCall(timer->get("stop"), {});
            timerInterpreter.advanceTimers(.025);
            check(timerEvents == 1 && !nsr::avmTruthy(timer->get("running")),
                  "Timer stop behavior failed");
            auto byteAbc = abc;
            byteAbc.names.resize(2);
            byteAbc.names[1] = "flash.utils::ByteArray";
            nsr::Avm2Interpreter byteInterpreter(byteAbc);
            auto byteArray = std::get<nsr::AvmObjectPtr>(byteInterpreter.run(timerBody));
            nsr::avmCall(byteArray->get("writeByte"), {255.});
            nsr::avmCall(byteArray->get("writeByte"), {7.});
            check(nsr::avmNumber(byteArray->get("length")) == 2. &&
                      nsr::avmNumber(byteArray->get("bytesAvailable")) == 2.,
                  "ByteArray write metadata failed");
            check(nsr::avmNumber(nsr::avmCall(byteArray->get("readUnsignedByte"), {})) == 255. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readUnsignedByte"), {})) == 7. &&
                      nsr::avmNumber(byteArray->get("bytesAvailable")) == 0.,
                  "ByteArray read behavior failed");
            nsr::avmCall(byteArray->get("clear"), {});
            nsr::avmCall(byteArray->get("writeBoolean"), {1.});
            nsr::avmCall(byteArray->get("writeShort"), {-1234.});
            nsr::avmCall(byteArray->get("writeInt"), {-123456.});
            check(nsr::avmNumber(nsr::avmCall(byteArray->get("readBoolean"), {})) == 1. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readShort"), {})) == -1234. &&
                      nsr::avmNumber(nsr::avmCall(byteArray->get("readInt"), {})) == -123456.,
                  "ByteArray numeric primitive behavior failed");
            auto matrixAbc = abc;
            matrixAbc.names.resize(2);
            matrixAbc.names[1] = "flash.geom::Matrix";
            nsr::Avm2Interpreter matrixInterpreter(matrixAbc);
            auto matrix = std::get<nsr::AvmObjectPtr>(matrixInterpreter.run(timerBody));
            nsr::avmCall(matrix->get("translate"), {4., 5.});
            nsr::avmCall(matrix->get("scale"), {2., 3.});
            check(nsr::avmNumber(matrix->get("tx")) == 4. &&
                      nsr::avmNumber(matrix->get("ty")) == 5. &&
                      nsr::avmNumber(matrix->get("a")) == 2. &&
                      nsr::avmNumber(matrix->get("d")) == 3.,
                  "Matrix transform methods failed");
            auto colorAbc = abc;
            colorAbc.names.resize(2);
            colorAbc.names[1] = "flash.geom::ColorTransform";
            nsr::Avm2Interpreter colorInterpreter(colorAbc);
            auto colorTransform = std::get<nsr::AvmObjectPtr>(colorInterpreter.run(timerBody));
            check(nsr::avmNumber(colorTransform->get("redMultiplier")) == 1. &&
                      nsr::avmNumber(colorTransform->get("alphaOffset")) == 0.,
                  "ColorTransform defaults failed");
            nsr::avmCall(colorTransform->get("concat"), {2., 1., 1., 1., 4., 0., 0., 0.});
            check(nsr::avmNumber(colorTransform->get("redMultiplier")) == 2. &&
                      nsr::avmNumber(colorTransform->get("redOffset")) == 4.,
                  "ColorTransform concat failed");
            auto bitmapAbc = abc;
            bitmapAbc.names.resize(2);
            bitmapAbc.names[1] = "flash.display::BitmapData";
            nsr::Avm2Interpreter bitmapInterpreter(bitmapAbc);
            auto bitmapData = std::get<nsr::AvmObjectPtr>(bitmapInterpreter.run(timerBody));
            bitmapData->set("width", 8.);
            bitmapData->set("height", 8.);
            bitmapData->set("fillColor", double(0xff0a0b0cu));
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {0., 0.})) == 0xff0a0b0c &&
                      nsr::avmNumber(nsr::avmCall(bitmapData->get("hitTest"), {7., 7.})) == 1.,
                  "BitmapData fill and hit testing failed");
            nsr::avmCall(bitmapData->get("setPixel32"), {2., 3., double(0xff112233u)});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {2., 3.})) == 0xff112233,
                  "BitmapData pixel round-trip failed");
            nsr::avmCall(bitmapData->get("fillRect"), {0., 0., 2., 2., double(0xffaabbccu)});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {1., 1.})) == 0xffaabbcc,
                  "BitmapData fillRect failed");
            nsr::avmCall(bitmapData->get("copyPixels"), {1., 1., 1., 1., 3., 3.});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {3., 3.})) == 0xffaabbcc,
                  "BitmapData copyPixels failed");
            nsr::avmCall(bitmapData->get("draw"), {1., 1., double(0xff010203u), 4., 4.});
            check(nsr::avmNumber(nsr::avmCall(bitmapData->get("getPixel32"), {4., 4.})) == 0xff010203,
                  "BitmapData draw failed");
            nsr::avmCall(bitmapData->get("lock"), {});
            check(nsr::avmTruthy(bitmapData->get("locked")), "BitmapData lock failed");
            nsr::avmCall(bitmapData->get("unlock"), {});
            nsr::avmCall(bitmapData->get("dispose"), {});
            check(!nsr::avmTruthy(bitmapData->get("locked")) &&
                      nsr::avmTruthy(bitmapData->get("disposed")) &&
                      nsr::avmNumber(bitmapData->get("width")) == 0.,
                  "BitmapData dispose lifecycle failed");
            auto sharedAbc = abc;
            sharedAbc.names.resize(2);
            sharedAbc.names[1] = "flash.net::SharedObject";
            nsr::Avm2Interpreter sharedInterpreter(sharedAbc);
            sharedInterpreter.setAssetRoot(libraryRoot.path());
            auto shared = std::get<nsr::AvmObjectPtr>(sharedInterpreter.run(timerBody));
            auto sharedData = std::get<nsr::AvmObjectPtr>(shared->get("data"));
            sharedData->set("score", 42.);
            check(nsr::avmNumber(sharedData->get("score")) == 42. &&
                      nsr::avmNumber(nsr::avmCall(shared->get("flush"), {})) == 0.,
                  "SharedObject data or flush failed");
            nsr::avmCall(shared->get("clear"), {});
            check(!sharedData->contains("score"), "SharedObject clear failed");
            sharedData->set("score", 73.);
            nsr::avmCall(shared->get("flush"), {});
            nsr::Avm2Interpreter sharedRestoredInterpreter(sharedAbc);
            sharedRestoredInterpreter.setAssetRoot(libraryRoot.path());
            auto sharedRestored = std::get<nsr::AvmObjectPtr>(sharedRestoredInterpreter.run(timerBody));
            auto restoredSharedData = std::get<nsr::AvmObjectPtr>(sharedRestored->get("data"));
            check(nsr::avmNumber(restoredSharedData->get("score")) == 73.,
                  "SharedObject offline persistence failed");
            nsr::avmCall(sharedRestored->get("clear"), {});
            sharedAbc.names.push_back("getLocal");
            nsr::Body sharedStaticBody;
            sharedStaticBody.locals = 1;
            sharedStaticBody.code = QByteArray::fromHex("600146020048");
            const auto sharedStatic = sharedInterpreter.run(sharedStaticBody);
            const auto sharedStaticObject = std::get_if<nsr::AvmObjectPtr>(&sharedStatic);
            const auto sharedStaticDataValue =
                sharedStaticObject && *sharedStaticObject ? (*sharedStaticObject)->get("data") : nsr::AvmValue{};
            check(sharedStaticObject && *sharedStaticObject &&
                      std::get_if<nsr::AvmObjectPtr>(&sharedStaticDataValue),
                  "SharedObject.getLocal static fallback did not return local state");
            auto netAbc = abc;
            netAbc.names.resize(2);
            netAbc.names[1] = "flash.net::URLRequest";
            netAbc.strings = {QString(), QString("https://example.invalid/game.swf")};
            nsr::Avm2Interpreter requestInterpreter(netAbc);
            nsr::Body requestBody;
            requestBody.locals = 1;
            requestBody.code = QByteArray::fromHex("642c014a010148");
            auto request = std::get<nsr::AvmObjectPtr>(requestInterpreter.run(requestBody));
            const auto requestHeaders = request ? request->get("requestHeaders") : nsr::AvmValue{};
            check(request && nsr::avmString(request->get("url")) ==
                          "https://example.invalid/game.swf" &&
                      nsr::avmString(request->get("method")) == "GET" &&
                      std::get_if<nsr::AvmObjectPtr>(&requestHeaders),
                  "URLRequest builtin construction failed");
            netAbc.names[1] = "flash.net::URLVariables";
            netAbc.strings[1] = "score=42&mode=arcade&encoded=a=b";
            nsr::Avm2Interpreter variablesInterpreter(netAbc);
            auto variables = std::get<nsr::AvmObjectPtr>(variablesInterpreter.run(requestBody));
            check(variables && nsr::avmString(variables->get("score")) == "42" &&
                      nsr::avmString(variables->get("mode")) == "arcade" &&
                      nsr::avmString(variables->get("encoded")) == "a=b",
                  "URLVariables query parsing failed");
            auto serializedAbc = netAbc;
            serializedAbc.names.resize(3);
            serializedAbc.names[2] = "toString";
            nsr::Avm2Interpreter serializedVariablesInterpreter(serializedAbc);
            nsr::Body serializedVariablesBody = requestBody;
            serializedVariablesBody.code = QByteArray::fromHex("642c014a010146020048");
            const auto serializedVariables = serializedVariablesInterpreter.run(serializedVariablesBody);
            check(nsr::avmString(serializedVariables) == "encoded=a%3Db&mode=arcade&score=42",
                  "URLVariables serialization failed");
            netAbc.names[1] = "flash.net::URLLoader";
            nsr::Avm2Interpreter loaderInterpreter(netAbc);
            auto loader = std::get<nsr::AvmObjectPtr>(loaderInterpreter.run(timerBody));
            int ioErrors = 0;
            loader->addEventListener("ioError", [&ioErrors](const std::vector<double> &) {
                ++ioErrors;
                return 0.;
            });
            nsr::avmCall(loader->get("load"), {});
            check(loader && ioErrors == 1 && nsr::avmNumber(loader->get("bytesLoaded")) == 0.,
                  "URLLoader offline failure path failed");
            check(nsr::avmNumber(loader->get("status")) == 404. &&
                      nsr::avmString(loader->get("error")) == "local resource not found",
                  "URLLoader local failure status was not retained");
            loader->set("url", QString("https://example.invalid/remote.json"));
            nsr::avmCall(loader->get("load"), {});
            check(nsr::avmString(loader->get("error")).contains("wayback-replay") &&
                      nsr::avmNumber(loader->get("status")) == 0.,
                  "URLLoader archive candidates were not exposed on offline failure");
            QFile localResource(libraryRoot.path() + "/loader-resource.txt");
            check(localResource.open(QIODevice::WriteOnly), "Cannot create local URLLoader fixture");
            localResource.write("offline fixture");
            localResource.close();
            nsr::Avm2Interpreter localLoaderInterpreter(netAbc);
            localLoaderInterpreter.setAssetRoot(libraryRoot.path());
            auto localLoader = std::get<nsr::AvmObjectPtr>(localLoaderInterpreter.run(timerBody));
            localLoader->set("url", QString("loader-resource.txt"));
            int localCompletions = 0;
            localLoader->addEventListener("complete", [&localCompletions](const std::vector<double> &) {
                ++localCompletions;
                return 0.;
            });
            nsr::avmCall(localLoader->get("load"), {});
            check(localCompletions == 1 && nsr::avmString(localLoader->get("data")) == "offline fixture" &&
                      nsr::avmNumber(localLoader->get("bytesLoaded")) == 15. &&
                      nsr::avmNumber(localLoader->get("status")) == 200. &&
                      nsr::avmTruthy(localLoader->get("connected")),
                  "URLLoader local-file success path failed");
            nsr::avmCall(localLoader->get("close"), {});
            check(!nsr::avmTruthy(localLoader->get("connected")),
                  "URLLoader close state failed");
            netAbc.names[1] = "flash.display::Loader";
            nsr::Avm2Interpreter displayLoaderInterpreter(netAbc);
            auto displayLoader =
                std::get<nsr::AvmObjectPtr>(displayLoaderInterpreter.run(timerBody));
            auto loaderInfo = std::get<nsr::AvmObjectPtr>(displayLoader->get("contentLoaderInfo"));
            int loaderErrors = 0;
            loaderInfo->addEventListener("ioError", [&loaderErrors](const std::vector<double> &) {
                ++loaderErrors;
                return 0.;
            });
            nsr::avmCall(displayLoader->get("load"), {});
            check(loaderInfo && loaderErrors == 1 && displayLoader->contains("unloadAndStop") &&
                      loaderInfo->contains("applicationDomain") && loaderInfo->contains("url"),
                  "Loader offline compatibility path failed");
            nsr::Avm2Interpreter localDisplayLoaderInterpreter(netAbc);
            localDisplayLoaderInterpreter.setAssetRoot(libraryRoot.path());
            auto localDisplayLoader =
                std::get<nsr::AvmObjectPtr>(localDisplayLoaderInterpreter.run(timerBody));
            auto localInfo = std::get<nsr::AvmObjectPtr>(localDisplayLoader->get("contentLoaderInfo"));
            localDisplayLoader->set("url", QString("loader-resource.txt"));
            int loaderCompletions = 0;
            localInfo->addEventListener("complete", [&loaderCompletions](const std::vector<double> &) {
                ++loaderCompletions;
                return 0.;
            });
            nsr::avmCall(localDisplayLoader->get("load"), {});
            check(loaderCompletions == 1 && localInfo->contains("content") &&
                      nsr::avmNumber(localInfo->get("bytesLoaded")) == 15.,
                  "Loader local-file success path failed");
            QFile nestedResource(libraryRoot.path() + "/nested.swf");
            check(nestedResource.open(QIODevice::WriteOnly), "Cannot create nested SWF fixture");
            nestedResource.write(bytes(dir + "/nested-frame-action-demo.swf"));
            nestedResource.close();
            localDisplayLoader->set("url", QString("nested.swf"));
            nsr::avmCall(localDisplayLoader->get("load"), {});
            const auto nestedContent = std::get<nsr::AvmObjectPtr>(localInfo->get("content"));
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 1 && nestedContent &&
                      nsr::avmTruthy(nestedContent->get("nestedMovieReady")) &&
                      !nsr::avmString(nestedContent->get("sourceHash")).isEmpty(),
                  "Loader did not retain a validated nested Movie");
            bool nestedPointerEvent = false;
            nestedContent->addEventListener("mouseDown", [&nestedPointerEvent](const std::vector<double> &) {
                nestedPointerEvent = true;
                return 0.;
            });
            localDisplayLoaderInterpreter.dispatchPointerEvent("mouseDown", 2., 2.);
            check(nestedPointerEvent && nsr::avmString(nestedContent->get("sourceRoot")) ==
                                           libraryRoot.path(),
                  "Nested Loader content was not routed as an isolated display target");
            nestedContent->set("x", 4.);
            nestedContent->set("y", 6.);
            nestedContent->set("scaleX", .5);
            nestedContent->set("scaleY", .75);
            nestedContent->set("alpha", .5);
            nestedContent->set("depth", -4.);
            nestedContent->set("clipX", 2.);
            nestedContent->set("clipY", 3.);
            nestedContent->set("clipWidth", 20.);
            nestedContent->set("clipHeight", 18.);
            const auto nestedFrames = localDisplayLoaderInterpreter.nestedMovieFrames(0, {64, 64});
            check(nestedFrames.size() == 1 && nestedFrames.front().x == 4. &&
                      nestedFrames.front().y == 6. && nestedFrames.front().scaleX == .5 &&
                      nestedFrames.front().scaleY == .75 && nestedFrames.front().alpha == .5 &&
                      nestedFrames.front().depth == -4 &&
                      nestedFrames.front().clip.width() == 20.,
                  "Nested Loader placement and clipping state was not retained");
            QFile nestedAsset(libraryRoot.path() + "/nested-data.txt");
            check(nestedAsset.open(QIODevice::WriteOnly), "Cannot create nested asset fixture");
            nestedAsset.write("nested asset");
            nestedAsset.close();
            const auto nestedAssetResult = localDisplayLoaderInterpreter.resolveNestedAsset(
                0, "nested-data.txt");
            check(nestedAssetResult.ok && nestedAssetResult.data == QByteArray("nested asset"),
                  "Nested asset lookup did not use the retained Movie source root");
            bool nestedScopedEvent = false;
            nestedContent->addEventListener("childEvent", [&nestedScopedEvent](const std::vector<double> &) {
                nestedScopedEvent = true;
                return 0.;
            });
            check(localDisplayLoaderInterpreter.dispatchNestedEvent(0, "childEvent") == 1 &&
                      nestedScopedEvent,
                  "Nested child event scope did not dispatch to its retained target");
            bool nestedFrameEvent = false;
            nestedContent->addEventListener("enterFrame", [&nestedFrameEvent](const std::vector<double> &) {
                nestedFrameEvent = true;
                return 0.;
            });
            localDisplayLoaderInterpreter.advanceNestedTimelines(0);
            check(nestedFrameEvent, "Nested child timeline did not emit its first enterFrame event");
            check(localDisplayLoaderInterpreter.executeNestedFrameScripts(0, 0) &&
                      !localDisplayLoaderInterpreter.executeNestedFrameScripts(99, 0),
                  "Nested AVM1 frame-script scope did not remain bounded");
            const auto nestedProvenance = localDisplayLoaderInterpreter.nestedMovieProvenance(0);
            check(nestedProvenance.value("source").toString().endsWith("/nested.swf") &&
                      !nestedProvenance.value("sourceHash").toString().isEmpty() &&
                      nestedProvenance.value("abcCount").toInt() ==
                          nestedProvenance.value("runtimeCount").toInt(),
                  "Nested child provenance was not retained");
            const auto nestedState = localDisplayLoaderInterpreter.snapshot();
            nsr::avmCall(localDisplayLoader->get("unloadAndStop"), {});
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 0,
                  "Loader unload did not release nested Movie state");
            localDisplayLoaderInterpreter.restoreSnapshot(nestedState);
            check(localDisplayLoaderInterpreter.nestedMovieCount() == 1,
                  "Nested Movie state was not restored");
            netAbc.names[1] = "flash.net::LocalConnection";
            nsr::Avm2Interpreter connectionInterpreter(netAbc);
            auto connection = std::get<nsr::AvmObjectPtr>(connectionInterpreter.run(timerBody));
            auto mediaAbc = abc;
            mediaAbc.names.resize(2);
            for (const auto builtin : {QString("flash.media::Video"), QString("flash.net::NetStream"),
                                       QString("flash.net::URLStream"), QString("flash.events::StatusEvent")}) {
                mediaAbc.names[1] = builtin;
                nsr::Avm2Interpreter mediaInterpreter(mediaAbc);
                auto mediaObject = std::get<nsr::AvmObjectPtr>(mediaInterpreter.run(timerBody));
                check(mediaObject != nullptr, "Portable compatibility builtin construction failed");
            }
            mediaAbc.names[1] = "flash.media::Video";
            nsr::Avm2Interpreter videoInterpreter(mediaAbc);
            auto video = std::get<nsr::AvmObjectPtr>(videoInterpreter.run(timerBody));
            mediaAbc.names[1] = "flash.net::NetStream";
            nsr::Avm2Interpreter streamInterpreter(mediaAbc);
            auto stream = std::get<nsr::AvmObjectPtr>(streamInterpreter.run(timerBody));
            nsr::avmCall(video->get("attachNetStream"), {});
            nsr::avmCall(stream->get("play"), {1.});
            nsr::avmCall(stream->get("seek"), {12.5});
            check(nsr::avmTruthy(video->get("netStreamAttached")) &&
                      nsr::avmTruthy(stream->get("playing")) &&
                      nsr::avmNumber(stream->get("position")) == 12.5 &&
                      nsr::avmString(stream->get("statusCode")) == "NetStream.Play.Start",
                  "Portable Video/NetStream state APIs failed");
            nsr::avmCall(stream->get("pause"), {});
            nsr::avmCall(stream->get("close"), {});
            check(!nsr::avmTruthy(stream->get("playing")) && nsr::avmTruthy(stream->get("closed")),
                  "NetStream pause/close state failed");
            check(nsr::avmString(stream->get("statusCode")) == "NetStream.Play.Stop" &&
                      nsr::avmString(stream->get("statusLevel")) == "status",
                  "NetStream status transition failed");
            mediaAbc.names[1] = "flash.net::NetConnection";
            nsr::Avm2Interpreter netConnectionInterpreter(mediaAbc);
            auto netConnection = std::get<nsr::AvmObjectPtr>(netConnectionInterpreter.run(timerBody));
            nsr::avmCall(netConnection->get("connect"), {});
            check(nsr::avmTruthy(netConnection->get("connected")) && netConnection->contains("client"),
                  "NetConnection offline state failed");
            check(nsr::avmString(netConnection->get("statusCode")) ==
                      "NetConnection.Connect.Success",
                  "NetConnection success status failed");
            nsr::avmCall(netConnection->get("close"), {});
            check(!nsr::avmTruthy(netConnection->get("connected")),
                  "NetConnection close state failed");
            netConnection->set("uri", QString("https://offline.invalid/app"));
            nsr::avmCall(netConnection->get("connect"), {});
            check(!nsr::avmTruthy(netConnection->get("connected")) &&
                      nsr::avmString(netConnection->get("statusCode")) ==
                          "NetConnection.Connect.Failed",
                  "NetConnection remote failure status failed");
            mediaAbc.names[1] = "flash.net::URLStream";
            nsr::Avm2Interpreter urlStreamInterpreter(mediaAbc);
            urlStreamInterpreter.setAssetRoot(libraryRoot.path());
            auto urlStream = std::get<nsr::AvmObjectPtr>(urlStreamInterpreter.run(timerBody));
            int streamCompletions = 0;
            int streamErrors = 0;
            urlStream->addEventListener("complete", [&streamCompletions](const std::vector<double> &) {
                ++streamCompletions;
                return 0.;
            });
            urlStream->addEventListener("ioError", [&streamErrors](const std::vector<double> &) {
                ++streamErrors;
                return 0.;
            });
            urlStream->set("url", QString("loader-resource.txt"));
            nsr::avmCall(urlStream->get("load"), {});
            nsr::avmCall(urlStream->get("readUTFBytes"), {7.});
            check(streamCompletions == 1 && streamErrors == 0 && nsr::avmTruthy(urlStream->get("connected")) &&
                      nsr::avmNumber(urlStream->get("bytesTotal")) == 15. &&
                      nsr::avmString(urlStream->get("lastRead")) == "offline" &&
                      nsr::avmString(urlStream->get("statusCode")) == "URLStream.Load.Complete",
                  "URLStream local-resource state failed");
            urlStream->set("url", QString("https://offline.invalid/resource"));
            nsr::avmCall(urlStream->get("load"), {});
            check(streamErrors == 1 && !nsr::avmTruthy(urlStream->get("connected")) &&
                      nsr::avmString(urlStream->get("statusCode")) == "URLStream.Load.Failed",
                  "URLStream offline failure behavior failed");
            check(nsr::avmString(urlStream->get("error")).contains("internet-archive-availability"),
                  "URLStream archive candidates were not exposed on offline failure");
            mediaAbc.names[1] = "flash.events::StatusEvent";
            nsr::Avm2Interpreter statusInterpreter(mediaAbc);
            auto status = std::get<nsr::AvmObjectPtr>(statusInterpreter.run(timerBody));
            status->set("type", QString("status"));
            status->set("code", QString("NetConnection.Connect.Success"));
            status->set("level", QString("status"));
            check(nsr::avmString(status->get("code")) == "NetConnection.Connect.Success" &&
                      nsr::avmString(status->get("level")) == "status" &&
                      nsr::avmString(status->get("status")).isEmpty(),
                  "StatusEvent state properties failed");
            nsr::avmCall(connection->get("connect"), {});
            const auto client = connection->get("client");
            check(nsr::avmTruthy(connection->get("connected")) &&
                      std::get_if<nsr::AvmObjectPtr>(&client),
                  "LocalConnection compatibility failed");
            nsr::avmCall(connection->get("close"), {});
            check(!nsr::avmTruthy(connection->get("connected")),
                  "LocalConnection close failed");
            auto soundAbc = abc;
            soundAbc.names.resize(2);
            soundAbc.names[1] = "flash.media::Sound";
            nsr::Avm2Interpreter soundInterpreter(soundAbc);
            soundInterpreter.setSoundAssets({{7, 4}, {13, 2}});
            soundInterpreter.setSoundFormats({{7, QString("PCM LE")}, {13, QString("codec 1")} });
            nsr::Body soundBody;
            soundBody.locals = 1;
            soundBody.code = QByteArray::fromHex("644a010048");
            auto soundObject = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            auto secondSound = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            secondSound->set("assetId", 7.);
            nsr::avmCall(soundObject->get("play"), {});
            nsr::avmCall(secondSound->get("play"), {});
            const auto firstChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            const auto secondChannel = std::get<nsr::AvmObjectPtr>(secondSound->get("channel"));
            check(firstChannel && secondChannel && firstChannel.get() != secondChannel.get(),
                  "Concurrent SoundChannel playback failed");
            const auto startEvents = soundInterpreter.takeSoundEvents();
            check(std::any_of(startEvents.cbegin(), startEvents.cend(), [](const nsr::SoundEvent &event) {
                      return event.action == "start" && event.assetId == 7;
                  }),
                  "Runtime sound start event was not queued");
            auto unsupportedSound = std::get<nsr::AvmObjectPtr>(soundInterpreter.run(soundBody));
            unsupportedSound->set("assetId", 13.);
            nsr::avmCall(unsupportedSound->get("play"), {});
            const auto unsupportedChannel =
                std::get<nsr::AvmObjectPtr>(unsupportedSound->get("channel"));
            check(unsupportedChannel && !nsr::avmTruthy(unsupportedChannel->get("assetLoaded")) &&
                      nsr::avmString(unsupportedSound->get("format")) == "codec 1",
                  "Unsupported sound codec was incorrectly marked playable");
            nsr::avmCall(soundObject->get("stop"), {});
            nsr::avmCall(secondSound->get("stop"), {});
            const auto stopEvents = soundInterpreter.takeSoundEvents();
            check(std::any_of(stopEvents.cbegin(), stopEvents.cend(), [](const nsr::SoundEvent &event) {
                      return event.action == "stop" && event.assetId == 7;
                  }),
                  "Runtime sound stop event was not queued");
            int soundEvents = 0;
            soundObject->addEventListener("soundComplete", [&soundEvents](const std::vector<double> &) {
                ++soundEvents;
                return 0.;
            });
            nsr::avmCall(soundObject->get("play"), {});
            soundInterpreter.advanceTimers(.05);
            auto activeChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            check(soundEvents == 1 && activeChannel->contains("leftPeak") &&
                      activeChannel->contains("soundTransform"),
                  "Sound completion callback failed");
            nsr::avmCall(soundObject->get("play"), {0., 1.});
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 1, "Sound loop completed too early");
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 2, "Sound loop completion callback failed");
            nsr::avmCall(soundObject->get("play"), {});
            const auto soundState = soundInterpreter.snapshot();
            const auto soundChannelBefore = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            const auto soundPositionBefore = nsr::avmNumber(soundChannelBefore->get("position"));
            soundInterpreter.advanceTimers(.01);
            soundInterpreter.restoreSnapshot(soundState);
            const auto soundChannelAfter = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            check(soundChannelAfter && nsr::avmNumber(soundChannelAfter->get("position")) ==
                                      soundPositionBefore,
                  "Active SoundChannel state did not restore");
            nsr::avmCall(soundObject->get("stop"), {});
            soundInterpreter.advanceTimers(.1);
            check(soundEvents == 2 && nsr::avmTruthy(
                                      std::get<nsr::AvmObjectPtr>(soundObject->get("channel"))
                                          ->get("stopped")),
                  "Sound stop did not cancel the active channel");
            soundAbc.names[1] = "flash.media::SoundChannel";
            nsr::Avm2Interpreter channelInterpreter(soundAbc);
            auto channel = std::get<nsr::AvmObjectPtr>(channelInterpreter.run(soundBody));
            channelInterpreter.advanceTimers(.25);
            check(nsr::avmNumber(channel->get("position")) >= 250.,
                  "SoundChannel position did not advance");
            nsr::avmCall(channel->get("stop"), {});
            check(nsr::avmTruthy(channel->get("stopped")) && channel->contains("soundTransform"),
                  "SoundChannel builtin construction failed");
            nsr::avmCall(channel->get("setSoundTransform"), {0.5, -0.5});
            check(nsr::avmNumber(channel->get("leftPeak")) > nsr::avmNumber(channel->get("rightPeak")),
                  "SoundChannel peak transform failed");
            nsr::avmCall(soundObject->get("play"), {});
            auto stoppedChannel = std::get<nsr::AvmObjectPtr>(soundObject->get("channel"));
            nsr::avmCall(stoppedChannel->get("stop"), {});
            soundInterpreter.advanceTimers(.05);
            check(soundEvents == 2, "Stopped sound still delivered completion");
            auto displayAbc = abc;
            displayAbc.names.resize(4);
            displayAbc.names[1] = "flash.display::Sprite";
            displayAbc.names[2] = "flash.display::MovieClip";
            displayAbc.names[3] = "flash.display::Stage";
            nsr::Avm2Interpreter displayInterpreter(displayAbc);
            nsr::Body spriteBody;
            spriteBody.locals = 1;
            spriteBody.code = QByteArray::fromHex("644a010048");
            auto spriteObject = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(spriteBody));
            auto secondSprite = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(spriteBody));
            int focusedKeys = 0;
            int unfocusedKeys = 0;
            spriteObject->addEventListener("keyDown", [&focusedKeys](const std::vector<double> &) {
                ++focusedKeys;
                return 0.;
            });
            secondSprite->addEventListener("keyDown", [&unfocusedKeys](const std::vector<double> &) {
                ++unfocusedKeys;
                return 0.;
            });
            spriteObject->set("focused", true);
            secondSprite->set("focused", false);
            check(displayInterpreter.dispatchGlobalEvent("keyDown", {65.}) == 1 && focusedKeys == 1 &&
                      unfocusedKeys == 0,
                  "Keyboard input was not routed to the focused target");
            spriteObject->set("tabEnabled", true);
            secondSprite->set("tabEnabled", true);
            spriteObject->set("visible", true);
            secondSprite->set("visible", true);
            spriteObject->set("focused", true);
            secondSprite->set("focused", false);
            int focusIn = 0, focusOut = 0;
            secondSprite->addEventListener("focusIn", [&focusIn](const std::vector<double> &) {
                ++focusIn;
                return 0.;
            });
            spriteObject->addEventListener("focusOut", [&focusOut](const std::vector<double> &) {
                ++focusOut;
                return 0.;
            });
            check(displayInterpreter.focusNext() && !nsr::avmTruthy(spriteObject->get("focused")) &&
                      nsr::avmTruthy(secondSprite->get("focused")) && focusIn == 1 && focusOut == 1,
                  "Tab focus traversal did not transfer focus");
            check(displayInterpreter.focusNext(true) && nsr::avmTruthy(spriteObject->get("focused")) &&
                      !nsr::avmTruthy(secondSprite->get("focused")),
                  "Reverse tab focus traversal failed");
            check(spriteObject && spriteObject->contains("graphics") &&
                      spriteObject->contains("hitTestPoint") && spriteObject->contains("transform") &&
                      spriteObject->contains("filters") && spriteObject->contains("scale9Grid"),
                  "Sprite builtin construction failed");
            nsr::avmCall(spriteObject->get("applyFilters"), {2.});
            check(nsr::avmNumber(spriteObject->get("filterCount")) == 2.,
                  "DisplayObject filter state failed");
            spriteObject->set("cacheAsBitmap", true);
            auto cacheMatrix = std::make_shared<nsr::AvmObject>();
            cacheMatrix->set("a", 2.);
            spriteObject->set("cacheAsBitmapMatrix", cacheMatrix);
            const auto cachedSnapshot = spriteObject->snapshot();
            auto restoredSprite = std::make_shared<nsr::AvmObject>();
            restoredSprite->restoreSnapshot(cachedSnapshot);
            check(nsr::avmTruthy(restoredSprite->get("cacheAsBitmap")) &&
                      nsr::avmNumber(std::get<nsr::AvmObjectPtr>(
                          restoredSprite->get("cacheAsBitmapMatrix"))->get("a")) == 2.,
                  "DisplayObject cache metadata was not preserved in snapshots");
            spriteObject->set("width", 20.);
            spriteObject->set("height", 10.);
            spriteObject->set("x", 10.);
            spriteObject->set("scaleX", 2.);
            nsr::avmCall(spriteObject->get("localToGlobal"), {3., 4.});
            check(nsr::avmNumber(spriteObject->get("lastGlobalX")) == 16.,
                  "DisplayObject localToGlobal failed");
            nsr::avmCall(spriteObject->get("requestFocus"), {});
            check(nsr::avmTruthy(spriteObject->get("focused")), "DisplayObject focus failed");
            check(nsr::avmNumber(nsr::avmCall(spriteObject->get("hitTestPoint"), {15., 5.})) == 1. &&
                      nsr::avmNumber(nsr::avmCall(spriteObject->get("hitTestPoint"), {55., 5.})) == 0.,
                  "Sprite hit testing failed");
            int pointerEvents = 0;
            spriteObject->addEventListener("mouseDown", [&pointerEvents](const std::vector<double> &) {
                ++pointerEvents;
                return 0.;
            });
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 1 &&
                      pointerEvents == 1,
                  "Display-tree pointer targeting failed");
            spriteObject->set("visible", false);
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 0,
                  "Invisible display object received pointer input");
            spriteObject->set("visible", true);
            spriteObject->set("mouseEnabled", false);
            check(displayInterpreter.dispatchPointerEvent("mouseDown", 15., 5., {15., 5., 1.}) == 0,
                  "Mouse-disabled display object received pointer input");
            spriteObject->set("mouseEnabled", true);
            spriteObject->set("rotation", 90.);
            nsr::avmCall(spriteObject->get("localToGlobal"), {1., 0.});
            check(std::abs(nsr::avmNumber(spriteObject->get("lastGlobalX")) - 10.) < 1e-6 &&
                      std::abs(nsr::avmNumber(spriteObject->get("lastGlobalY")) - 2.) < 1e-6,
                  "DisplayObject rotation transform failed");
            auto graphics = std::get<nsr::AvmObjectPtr>(spriteObject->get("graphics"));
            nsr::avmCall(graphics->get("drawRect"), {0., 0., 20., 10.});
            check(nsr::avmNumber(graphics->get("commandCount")) == 1. &&
                      nsr::avmString(graphics->get("lastCommand")) == "drawRect",
                  "Graphics command state failed");
            nsr::avmCall(spriteObject->get("startDrag"), {});
            check(nsr::avmTruthy(spriteObject->get("dragging")), "Sprite startDrag failed");
            nsr::avmCall(spriteObject->get("stopDrag"), {});
            check(!nsr::avmTruthy(spriteObject->get("dragging")), "Sprite stopDrag failed");
            nsr::Body movieClipBody = spriteBody;
            movieClipBody.code = QByteArray::fromHex("644a020048");
            auto movieClip = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(movieClipBody));
            check(movieClip && nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 1.,
                  "MovieClip builtin construction failed");
            nsr::avmCall(movieClip->get("gotoAndStop"), {4.});
            check(!nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 4. &&
                      !displayInterpreter.takeFrameRequest(),
                  "MovieClip gotoAndStop behavior failed");
            movieClip->set("totalFrames", 5.);
            nsr::avmCall(movieClip->get("gotoAndPlay"), {2.});
            check(nsr::avmTruthy(movieClip->get("playing")) &&
                      nsr::avmNumber(movieClip->get("currentFrame")) == 2. &&
                      !displayInterpreter.takeFrameRequest(),
                  "MovieClip gotoAndPlay behavior failed");
            nsr::avmCall(movieClip->get("nextFrame"), {});
            nsr::avmCall(movieClip->get("nextFrame"), {});
            nsr::avmCall(movieClip->get("prevFrame"), {});
            check(nsr::avmNumber(movieClip->get("currentFrame")) == 3.,
                  "MovieClip nextFrame or prevFrame behavior failed");
            nsr::Body stageBody = spriteBody;
            stageBody.code = QByteArray::fromHex("644a030048");
            auto stage = std::get<nsr::AvmObjectPtr>(displayInterpreter.run(stageBody));
            check(stage && stage->contains("graphics") && stage->contains("invalidate") &&
                      nsr::avmNumber(stage->get("stageWidth")) == 650.,
                  "Stage builtin construction failed");
            auto vectorAbc = abc;
            vectorAbc.names.resize(6);
            vectorAbc.names[1] = "__AS3__.vec::Vector.<int>";
            vectorAbc.names[2] = "push";
            vectorAbc.names[3] = "insertAt";
            vectorAbc.names[4] = "removeAt";
            vectorAbc.names[5] = "length";
            nsr::Body vectorCtor;
            vectorCtor.locals = 1;
            vectorCtor.maxStack = 4;
            vectorCtor.code = QByteArray::fromHex("6424024a010148");
            nsr::Avm2Interpreter vectorInterpreter(vectorAbc);
            auto vectorValue = vectorInterpreter.run(vectorCtor);
            auto vector = std::get<nsr::AvmObjectPtr>(vectorValue);
            check(vector && vector->contains("__vector") &&
                      nsr::avmString(vector->get("__vectorType")) == "int" &&
                      nsr::avmNumber(vector->get("length")) == 2.,
                  "Typed Vector construction failed");
            nsr::Body vectorOps = vectorCtor;
            vectorOps.code = QByteArray::fromHex("6424024a01012a240946020148");
            check(nsr::avmNumber(vectorInterpreter.run(vectorOps)) == 3.,
                  "Vector push failed");
            nsr::Body vectorInsert = vectorCtor;
            vectorInsert.code = QByteArray::fromHex("6424024a01012a2400240746030229660548");
            check(nsr::avmNumber(vectorInterpreter.run(vectorInsert)) == 3.,
                  "Vector insertAt failed");
            nsr::Body nestedVector = vectorCtor;
            vectorAbc.names[1] = "__AS3__.vec::Vector.<Vector.<int>>";
            check(nsr::avmString(std::get<nsr::AvmObjectPtr>(vectorInterpreter.run(nestedVector))
                                     ->get("__vectorType")) == "Vector.<int>",
                  "Multidimensional Vector type was not preserved");
            nsr::Body badVector = vectorCtor;
            badVector.code = QByteArray::fromHex("6424014a0101240146040148");
            bool vectorBounds = false;
            try {
                vectorInterpreter.run(badVector);
            } catch (...) {
                vectorBounds = true;
            }
            check(vectorBounds, "Vector removeAt accepted an out-of-range index");
        }
        for (int run = 0; run < 3; ++run) {
            nsr::NativeCompiler jit;
            auto result = jit.compile({abc});
            check(result.compiled == 2 && result.rejected == 0, "Expected native compilation");
            check(jit.invoke(0, 1, {18.5}) == 42., "Native result mismatch");
            check(jit.invoke(0, 1, {-4}) == -3., "Native negative result mismatch");
            bool bad = false;
            try {
                jit.invoke(0, 1, {});
            } catch (...) {
                bad = true;
            }
            check(bad, "Invalid native invocation accepted");
        }
        {
            auto optional = abc;
            optional.methods[1].flags = 0x08; // HAS_OPTIONAL
            optional.methods[1].optional = {{0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({optional});
            const auto omitted = jit.invoke(0, 1, {});
            const auto supplied = jit.invoke(0, 1, {18.5});
            check(result.rejected == 0 && result.compiled == 2 && omitted == 5. &&
                      supplied == 42.,
                  "Optional numeric parameter lowering failed");
            bool excess = false;
            try {
                jit.invoke(0, 1, {1., 2.});
            } catch (...) {
                excess = true;
            }
            check(excess, "Optional numeric parameter accepted excess arguments");
        }
        for (const auto flag : {uint8_t(0x01), uint8_t(0x04)}) {
            auto variadic = abc;
            variadic.methods[1].flags = flag;
            nsr::NativeCompiler jit;
            const auto result = jit.compile({variadic});
            check(result.rejected == 0 && jit.invoke(0, 1, {18.5, 99.}) == 42.,
                  "Arguments/rest numeric method lowering failed");
            bool missing = false;
            try {
                jit.invoke(0, 1, {});
            } catch (...) {
                missing = true;
            }
            check(missing, "Arguments/rest method accepted missing required parameter");
        }
        {
            auto handled = abc;
            handled.bodies[1].exceptions = 1;
            handled.bodies[1].handlers = {{0, uint32_t(handled.bodies[1].code.size()),
                                           uint32_t(handled.bodies[1].code.size()), 0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({handled});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "Non-throwing numeric exception metadata was rejected");
        }
        {
            auto objectException = abc;
            objectException.names.push_back("Object");
            const auto objectType = uint32_t(objectException.names.size() - 1);
            objectException.methods[1].result = objectType;
            objectException.methods[1].params = {objectType};
            objectException.bodies[1].locals = 2;
            objectException.bodies[1].code = QByteArray::fromHex("d148");
            objectException.bodies[1].exceptions = 1;
            objectException.bodies[1].handlers = {{0, 2, 2, 0, 0}};
            auto value = std::make_shared<nsr::AvmObject>();
            nsr::NativeCompiler jit;
            const auto result = jit.compile({objectException});
            const auto returned = jit.invokeValue(0, 1, {value});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      std::get<nsr::AvmObjectPtr>(returned) == value,
                  "Object AVM2 method with exception metadata was rejected");
        }
        {
            auto catchScope = abc;
            catchScope.bodies[1].code = QByteArray::fromHex("5a0048");
            catchScope.bodies[1].exceptions = 1;
            catchScope.bodies[1].handlers = {{0, 3, 3, 0, 0}};
            nsr::Avm2Interpreter interpreter(catchScope);
            const auto value = interpreter.run(catchScope.bodies[1], {18.5});
            const auto object = std::get_if<nsr::AvmObjectPtr>(&value);
            check(object && *object && nsr::avmNumber((*object)->get("target")) == 3.,
                  "newcatch did not materialize bounded catch scope");
        }
        {
            auto thrown = abc;
            thrown.bodies[1].code = QByteArray::fromHex("24020329242a48");
            thrown.bodies[1].exceptions = 1;
            thrown.bodies[1].handlers = {{0, 3, 3, 0, 0}};
            nsr::NativeCompiler jit;
            const auto result = jit.compile({thrown});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "Numeric exception handler fallback failed");
        }
        {
            auto activation = abc;
            activation.methods[1].flags = 0x02; // NEED_ACTIVATION
            nsr::NativeCompiler jit;
            const auto result = jit.compile({activation});
            check(result.rejected == 0 && result.compiled == 2 && result.interpreted == 0 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "NEED_ACTIVATION metadata incorrectly blocked native execution");
        }
        {
            auto defaultLocal = abc;
            defaultLocal.methods[1].params.clear();
            defaultLocal.bodies[1].locals = 2;
            defaultLocal.bodies[1].code = QByteArray::fromHex("d148");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({defaultLocal});
            check(result.rejected == 0 && jit.invoke(0, 1, {}) == 0.,
                  "Numeric default local was not initialized");
        }
        {
            auto typedFallback = abc;
            typedFallback.names.push_back("Object");
            const auto objectType = uint32_t(typedFallback.names.size() - 1);
            typedFallback.methods[1].result = objectType;
            typedFallback.methods[1].params = {objectType};
            typedFallback.bodies[1].locals = 2;
            typedFallback.bodies[1].code = QByteArray::fromHex("d148");
            auto object = std::make_shared<nsr::AvmObject>();
            nsr::NativeCompiler jit;
            const auto result = jit.compile({typedFallback});
            const auto returned = jit.invokeValue(0, 1, {object});
            check(result.interpreted >= 1 && result.rejected == 0 &&
                      std::get<nsr::AvmObjectPtr>(returned) == object,
                  "Object-typed AVM2 method did not use the interpreter fallback");
            auto voidFallback = typedFallback;
            voidFallback.methods[1].result = 0;
            voidFallback.methods[1].params.clear();
            voidFallback.bodies[1].locals = 1;
            voidFallback.bodies[1].code = QByteArray::fromHex("47");
            nsr::NativeCompiler voidJit;
            const auto voidResult = voidJit.compile({voidFallback});
            check(voidResult.interpreted == 1 && voidResult.rejected == 0 &&
                      std::holds_alternative<std::monostate>(voidJit.invokeValue(0, 1)),
                  "Void AVM2 method did not use the interpreter fallback");
        }
        {
            auto callVoid = abc;
            callVoid.names.resize(2);
            callVoid.names[1] = "mark";
            callVoid.bodies[1].locals = 3;
            callVoid.bodies[1].code = QByteArray::fromHex("d1d24f010147");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({callVoid});
            check(result.interpreted >= 1 && result.rejected == 0,
                  "callpropvoid method did not use the interpreter fallback");
        }
        auto comparisons = abc;
        comparisons.bodies[1].code = QByteArray::fromHex("d12405a42402ab48");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({comparisons});
            check(result.compiled == 2 && jit.invoke(0, 1, {18.5}) == 0.,
                  "Numeric modulo/comparison lowering failed");
        }
        {
            auto logicalNot = abc;
            logicalNot.bodies[1].code = QByteArray::fromHex("24009648");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({logicalNot});
            check(result.interpreted == 1 && result.rejected == 0 &&
                      jit.invoke(0, 1) == 1.,
                  "AVM2 not opcode did not use the interpreter fallback");
        }
        auto branched = abc;
        branched.bodies[1].code = QByteArray::fromHex("242a1000000048");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({branched});
            check(result.interpreted == 1 && jit.invoke(0, 1, {18.5}) == 42.,
                  "Numeric branch interpreter failed");
        }
        {
            auto comparedBranch = abc;
            // pushbyte 1; pushbyte 1; ifeq (zero offset); pushbyte 42; return.
            comparedBranch.bodies[1].code = QByteArray::fromHex("2401240113000000242a48");
            nsr::NativeCompiler jit;
            const auto result = jit.compile({comparedBranch});
            check(result.interpreted == 1 && result.rejected == 0 &&
                      jit.invoke(0, 1, {18.5}) == 42.,
                  "AVM2 ifeq interpreter fallback failed");
        }
        {
            nsr::Body conditional;
            conditional.locals = 1;
            conditional.maxStack = 1;
            conditional.code = QByteArray::fromHex("2611000000242a48");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(conditional)) == 42.,
                  "AVM2 iftrue interpreter fallback failed");
        }
        {
            auto switched = abc;
            // pushbyte 0; lookupswitch (default -> 0, case 0 -> 42).
            switched.bodies[1].code.clear();
            for (const auto byte : {0x24, 0x00, 0x1b, 0x0b, 0x00, 0x00, 0x00,
                                    0x08, 0x00, 0x00, 0x24, 0x2a, 0x48, 0x24, 0x00, 0x48})
                switched.bodies[1].code.append(char(byte));
            nsr::Avm2Interpreter interpreter(switched);
            check(nsr::avmNumber(interpreter.run(switched.bodies[1])) == 42.,
                  "AVM2 lookupswitch control flow failed");
            switched.bodies[1].code[1] = char(1);
            check(nsr::avmNumber(interpreter.run(switched.bodies[1])) == 0.,
                  "AVM2 lookupswitch default branch failed");
            switched.bodies[1].code = QByteArray::fromHex("24001b000000ffffffff03");
            bool truncatedSwitchRejected = false;
            try {
                interpreter.run(switched.bodies[1]);
            } catch (const std::exception &error) {
                truncatedSwitchRejected = QString::fromUtf8(error.what()).contains("lookupswitch table");
            }
            check(truncatedSwitchRejected, "Oversized AVM2 lookupswitch table was not bounded");
        }
        auto scoped = abc;
        scoped.bodies[1].code.prepend(QByteArray::fromHex("d030"));
        scoped.bodies[1].maxScope = 1;
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({scoped});
            check(result.compiled == 2 && jit.invoke(0, 1, {18.5}) == 42.,
                  "Receiver scope numeric method failed");
        }
        auto unsupported = abc;
        unsupported.bodies[1].code = QByteArray::fromHex("ff48");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({unsupported});
            check(result.rejected == 1 && !jit.contains(0, 1), "Unsupported opcode was compiled");
        }
        // 0x99 is not assigned a standard AVM2 stack contract. Keep it
        // explicitly rejected until a producer/specification establishes its
        // operands and result semantics; treating it as an arithmetic alias
        // would silently corrupt game logic.
        auto reservedOpcode = abc;
        reservedOpcode.bodies[1].code = QByteArray::fromHex("242a24019948");
        bool reservedRejected = false;
        try {
            nsr::Avm2Interpreter reservedInterpreter(reservedOpcode);
            reservedInterpreter.run(reservedOpcode.bodies[1]);
        } catch (const std::exception &error) {
            reservedRejected = QString::fromUtf8(error.what()).contains("0x99");
        }
        check(reservedRejected, "Reserved AVM2 opcode 0x99 lost its explicit diagnostic");
        auto producerReserved = abc;
        producerReserved.bodies[1].code = QByteArray::fromHex("8b48");
        bool producerReservedRejected = false;
        try {
            nsr::Avm2Interpreter producerInterpreter(producerReserved);
            producerInterpreter.run(producerReserved.bodies[1]);
        } catch (const std::exception &error) {
            producerReservedRejected = QString::fromUtf8(error.what()).contains("0x8b");
        }
        check(producerReservedRejected,
              "Producer-specific AVM2 opcode 0x8b lost its explicit diagnostic");
        auto nullLiteral = abc;
        nullLiteral.bodies[1].code = QByteArray::fromHex("2029242a48");
        {
            nsr::NativeCompiler jit;
            const auto result = jit.compile({nullLiteral});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      nsr::avmNumber(jit.invokeValue(0, 1, {})) == 42.,
                  "Interpreter fallback did not retain AVM2 null literal semantics");
        }
        auto undefinedLiteral = abc;
        undefinedLiteral.bodies[1].code = QByteArray::fromHex("2129242a48");
        {
            nsr::NativeCompiler jit;
            const auto result = jit.compile({undefinedLiteral});
            check(result.rejected == 0 && result.interpreted == 1 &&
                      nsr::avmNumber(jit.invokeValue(0, 1, {})) == 42.,
                  "Interpreter fallback did not retain AVM2 undefined literal semantics");
        }
        {
            auto dispatchObject = std::make_shared<nsr::AvmObject>();
            dispatchObject->set("method0", nsr::AvmFunction([](const std::vector<double> &) {
                return 123.;
            }));
            nsr::Body interfaceCall;
            interfaceCall.locals = 2;
            interfaceCall.code = QByteArray::fromHex("d124004d000148");
            nsr::Avm2Interpreter dispatchInterpreter(abc);
            check(nsr::avmNumber(dispatchInterpreter.run(interfaceCall,
                                                          {nsr::AvmValue(dispatchObject)})) == 123.,
                  "AVM2 callinterface method-slot dispatch failed");
        }
        const std::vector<QByteArray> interpreterCoverage = {
            QByteArray::fromHex("240329"),       // throw
            QByteArray::fromHex("060029242a48"), // dxns
            QByteArray::fromHex("080029242a48"), // kill
            QByteArray::fromHex("240007242a48"), // dxnslate
            QByteArray::fromHex("0a29242a48"),   // lf32x4 fallback
            QByteArray::fromHex("240124020b242a48"), // sf32x4
            QByteArray::fromHex("240124021e29242a48"), // nextname
            QByteArray::fromHex("24003829242a48"), // lf32 fallback
            QByteArray::fromHex("24003929242a48"), // lf64 fallback
            QByteArray::fromHex("2c0029242a48"), // pushstring
            QByteArray::fromHex("2329242a48"),   // nextvalue
            QByteArray::fromHex("330029242a48"), // pushdecimal
            QByteArray::fromHex("3d29242a48"),   // sf32 fallback
            QByteArray::fromHex("240124023a29242a48"), // si8
            QByteArray::fromHex("5e0029242a48"), // findproperty
            QByteArray::fromHex("24012402a529242a48"), // lshift/bitwise family
            QByteArray::fromHex("24012402a82948"), // bitand, then return
            QByteArray::fromHex("2712000000242a48"), // iffalse
            QByteArray::fromHex("2401240214000000242a48"), // ifge
            QByteArray::fromHex("9201242a48"), // inclocal
            QByteArray::fromHex("eb00242a48"), // producer declocal_i
            QByteArray::fromHex("ed00242a48"), // wide producer declocal
            QByteArray::fromHex("24008a48"), // checkfilter compatibility marker
            QByteArray::fromHex("24022403c548"), // extended add_i
            QByteArray::fromHex("20440100"), // callstatic dispatch path
            QByteArray::fromHex("20430000"), // callmethod dispatch path
            QByteArray::fromHex("5f0029242a48"), // finddef lookup path
            QByteArray::fromHex("5c0029242a48"), // findpropglobal lookup path
            QByteArray::fromHex("20590048"), // getdescendants fallback
            QByteArray::fromHex("5a0048"), // newcatch scope fallback
            QByteArray::fromHex("2400ef00000048"), // debug metadata no-op
            QByteArray::fromHex("24007948"), // convert_f
            QByteArray::fromHex("24007a48"), // unplus
            QByteArray::fromHex("24007b48"), // convert_f4 fallback
            QByteArray::fromHex("540048"), // pushfloat4 fallback
            QByteArray::fromHex("f00048"), // debugline metadata
            QByteArray::fromHex("f10048"), // debugfile metadata
            QByteArray::fromHex("f20048"), // bkptline metadata
            QByteArray::fromHex("f348"), // timestamp metadata marker
            QByteArray::fromHex("24000148"), // bkpt without an operand
            QByteArray::fromHex("24008f0048"), // negate_p number-context fallback
            QByteArray::fromHex("24012402b50048"), // add_p
            QByteArray::fromHex("24012402b60048"), // subtract_p
            QByteArray::fromHex("24012402b70048"), // multiply_p
            QByteArray::fromHex("24012402b80048"), // divide_p
            QByteArray::fromHex("24012402b90048"), // modulo_p
            QByteArray::fromHex("9401d148"), // standard declocal
            QByteArray::fromHex("242a9548"), // typeof
            QByteArray::fromHex("204b0000"), // callsuperid dispatch path
            QByteArray::fromHex("204d0000"), // callinterface dispatch path
            QByteArray::fromHex("20530048"), // applytype with no parameters
            QByteArray::fromHex("2401e048"), // esc_xelem
            QByteArray::fromHex("2401e148"), // esc_xattr
            QByteArray::fromHex("24015048"), // sxi1
            QByteArray::fromHex("24ff5148"), // sxi8
            QByteArray::fromHex("24ff5248"), // sxi16
            QByteArray::fromHex("310048"), // pushnamespace
            QByteArray::fromHex("3448"), // pushdnan
            QByteArray::fromHex("24013648"), // li16
            QByteArray::fromHex("24013748"), // li32
            QByteArray::fromHex("240124013c48"), // si32
            QByteArray::fromHex("240124023e242a48"), // sf64 fallback
            QByteArray::fromHex("20b20048"), // istype with null value
            QByteArray::fromHex("20e80048"), // wide istype
            QByteArray::fromHex("2020b148"), // instanceof
            QByteArray::fromHex("24012402a7242a48"), // urshift
            QByteArray::fromHex("24012402ad48"), // less than
            QByteArray::fromHex("24012402ae48"), // less than or equal
            QByteArray::fromHex("24012402af48"), // greater than
            QByteArray::fromHex("24012402b048"), // greater than or equal
            QByteArray::fromHex("d0f52947") // verifypass compatibility marker
        };
        for (size_t coverageIndex = 0; coverageIndex < interpreterCoverage.size(); ++coverageIndex) {
            const auto &code = interpreterCoverage[coverageIndex];
            auto bodyCoverage = abc;
            bodyCoverage.bodies[1].code = code;
            nsr::NativeCompiler jit;
            const auto result = jit.compile({bodyCoverage});
            if (!(result.rejected == 0 && jit.contains(0, 1)))
                throw std::runtime_error("AVM2 interpreter coverage case was still rejected: " +
                                         std::to_string(coverageIndex));
        }
        {
            nsr::Body breakpoint;
            breakpoint.locals = 1;
            breakpoint.code = QByteArray::fromHex("24000148");
            nsr::Avm2Interpreter interpreter(abc);
            check(nsr::avmNumber(interpreter.run(breakpoint, {})) == 0.,
                  "AVM2 bkpt incorrectly consumed a following operand");
        }
        {
            auto inObject = std::make_shared<nsr::AvmObject>();
            inObject->setDictionaryValue(nsr::AvmValue(0.), 1.);
            nsr::Body inBody;
            inBody.locals = 1;
            // This runtime's bounded in path consumes the property name then
            // the object, matching the established fallback stack contract.
            inBody.code = QByteArray::fromHex("2400d0b448");
            nsr::Avm2Interpreter inInterpreter(abc);
            check(nsr::avmTruthy(inInterpreter.run(inBody, {}, inObject)),
                  "AVM2 in opcode 0xb4 did not find an object property");
        }
        auto underflow = abc;
        underflow.bodies[1].code = QByteArray::fromHex("a048");
        {
            nsr::NativeCompiler jit;
            auto result = jit.compile({underflow});
            check(result.rejected == 1, "Stack underflow was compiled");
        }
        for (int n = 0; n < bytes(dir + "/numeric.abc").size(); ++n) {
            bool bad = false;
            try {
                nsr::Abc::parse(bytes(dir + "/numeric.abc").left(n), "bad");
            } catch (...) {
                bad = true;
            }
            check(bad, "Truncated ABC accepted");
        }
        nsr::Session s;
        {
            QTemporaryDir artifactDir;
            check(artifactDir.isValid(), "Artifact test directory unavailable");
            nsr::GameArtifactManager artifacts(artifactDir.path());
            const auto artifact = artifacts.ensure(dir + "/square-C.swf",
                                                    QCoreApplication::applicationFilePath());
            check(!artifact.isEmpty() && artifacts.inspect(dir + "/square-C.swf").current,
                  "Compiled worker artifact was not manifest-validated");
            nsr::CompileResult compilationManifest;
            compilationManifest.compiled = 3;
            compilationManifest.interpreted = 1;
            artifacts.recordCompilation(dir + "/square-C.swf", compilationManifest);
            check(artifacts.inspect(dir + "/square-C.swf").codeCurrent,
                  "SWF-specific compilation manifest was not source/ABI validated");
            const auto codeMovie = nsr::Movie::load(dir + "/avm2-demo.swf");
            artifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                        codeMovie->abc);
            QFile codeFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(codeFile.open(QIODevice::ReadOnly), "Compilation manifest was not written");
            const auto codeObject = QJsonDocument::fromJson(codeFile.readAll()).object();
            check(codeObject.value("methods").toArray().size() == int(codeMovie->abc.front().bodies.size()) &&
                      !codeObject.value("methods").toArray().at(0).toObject()["code"].toString().isEmpty(),
                  "Compilation manifest did not retain SWF method bytecode");
            check(!artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Validated compilation plan could not be loaded");
            // Session startup consumes the validated serialized method bodies
            // while Movie::load still supplies the original SWF assets.
            nsr::GameArtifactManager defaultArtifacts;
            defaultArtifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                               codeMovie->abc);
            nsr::Session persistedSession;
            persistedSession.open(dir + "/avm2-demo.swf");
            check(persistedSession.compilationPlanLoaded && persistedSession.movie &&
                      !persistedSession.movie->assets.empty(),
                  "Session did not reload validated code while retaining SWF assets");
            auto bytecodeTampered = codeObject;
            auto methodArray = bytecodeTampered.value("methods").toArray();
            auto methodObject = methodArray.at(0).toObject();
            methodObject["code"] = QStringLiteral("AA==");
            methodArray[0] = methodObject;
            bytecodeTampered["methods"] = methodArray;
            QFile bytecodeFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(bytecodeFile.open(QIODevice::WriteOnly | QIODevice::Truncate),
                  "Could not tamper serialized method plan");
            const auto bytecodeData = QJsonDocument(bytecodeTampered).toJson(QJsonDocument::Compact);
            bytecodeFile.write(bytecodeData);
            bytecodeFile.close();
            check(artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Tampered serialized method bytecode was accepted");
            artifacts.recordCompilation(dir + "/avm2-demo.swf", compilationManifest,
                                        codeMovie->abc);
            QTemporaryDir besideDir;
            check(besideDir.isValid(), "Runnable sidecar directory unavailable");
            const auto besideSwf = besideDir.path() + "/movie.swf";
            const auto besideManifest = besideDir.path() + "/movie.nsr-run";
            check(QFile::copy(dir + "/square-C.swf", besideSwf),
                  "Could not create runnable sidecar SWF");
            nsr::RunnableManifest sidecar;
            sidecar.swfPath = "movie.swf";
            sidecar.swfSha256 = QCryptographicHash::hash(bytes(dir + "/square-C.swf"),
                                                         QCryptographicHash::Sha256);
            sidecar.target = QSysInfo::buildAbi();
            sidecar.compiler = "test";
            sidecar.write(besideManifest);
            const auto loadedSidecar = nsr::RunnableManifest::read(besideManifest);
            check(loadedSidecar.resolveSwf(besideManifest) == besideSwf,
                  "Runnable manifest did not resolve its sidecar original SWF");
            auto tampered = codeObject;
            tampered["sha256"] = QString(64, '0');
            QFile tamperedFile(artifacts.codeManifestPath(dir + "/avm2-demo.swf"));
            check(tamperedFile.open(QIODevice::WriteOnly | QIODevice::Truncate),
                  "Could not tamper compilation manifest");
            const auto tamperedData = QJsonDocument(tampered).toJson(QJsonDocument::Compact);
            tamperedFile.write(tamperedData);
            tamperedFile.close();
            check(artifacts.readCompilationPlan(dir + "/avm2-demo.swf").isEmpty(),
                  "Tampered compilation plan was accepted");
            const auto copiedSwf = artifactDir.path() + "/source.swf";
            check(QFile::copy(dir + "/square-C.swf", copiedSwf),
                  "Could not create mutable artifact source");
            const auto firstArtifact = artifacts.ensure(copiedSwf,
                                                        QCoreApplication::applicationFilePath());
            check(!firstArtifact.isEmpty() && artifacts.inspect(copiedSwf).current,
                  "Initial source-hash artifact was not current");
            QFile mutated(copiedSwf);
            check(mutated.open(QIODevice::Append) && mutated.write("x", 1) == 1,
                  "Could not mutate artifact source");
            mutated.close();
            check(!artifacts.inspect(copiedSwf).current,
                  "Changed SWF source incorrectly reused the old artifact");
            check(!artifacts.inspect(copiedSwf).codeCurrent,
                  "Changed SWF source incorrectly reused compilation metadata");
            const auto secondArtifact = artifacts.ensure(copiedSwf,
                                                         QCoreApplication::applicationFilePath());
            check(!secondArtifact.isEmpty() && secondArtifact != firstArtifact &&
                      artifacts.inspect(copiedSwf).current,
                  "Changed SWF source did not receive a new artifact");
            auto manifest = nsr::RunnableManifest::read(
                artifacts.manifestPath(dir + "/square-C.swf"));
            manifest.target = "mismatched-target";
            manifest.write(artifacts.manifestPath(dir + "/square-C.swf"));
            check(!artifacts.inspect(dir + "/square-C.swf").current,
                  "Artifact with mismatched target ABI was reused");
        }
        s.open(dir + "/square-C.swf");
        check(s.playable && s.capabilityState() == "interactive",
              "Simple movie capability was not interactive");
        auto image = s.movie->render(0, {650, 550});
        check(image.pixelColor(110, 110) == QColor(55, 201, 235), "Shape fill incorrect");
        check(image.pixelColor(10, 10) == QColor(24, 34, 52), "Background incorrect");
        const QVector<nsr::RuntimeRenderItem> runtimeItems{
            {1, 0, QTransform::fromTranslate(300., 200.), 1.}};
        const auto composedImage = s.movie->render(0, {650, 550}, -1, nullptr, runtimeItems);
        check(composedImage.pixelColor(310, 210) == QColor(55, 201, 235),
              "Runtime-created display object was not composited over the timeline");
        s.open(dir + "/as3-timeline.swf");
        check(s.playable, "AS3 flag alone incorrectly requires scripts");
        s.open(dir + "/nested.swf");
        check(s.playable, "Nested sprite not supported");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Nested sprite render incorrect");
        s.open(dir + "/nested-frame-action-demo.swf");
        check(s.playable && s.paused && s.movie->sprites.value(3).frameScripts.contains(0),
              "Nested sprite frame action was not retained or executed");
        s.open(dir + "/late-timeline-binding-demo.swf");
        {
            const auto rootValue = s.avm2GlobalProperty(0, "root");
            const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
            check(root && *root, "Late timeline fixture did not construct its document root");
            const auto wrapperValue = (*root)->get("wrapper");
            const auto wrapper = std::get_if<nsr::AvmObjectPtr>(&wrapperValue);
            check(wrapper && *wrapper, "Late timeline wrapper was not bound");
            const auto controlValue = (*wrapper)->get("control");
            const auto control = std::get_if<nsr::AvmObjectPtr>(&controlValue);
            check(control && *control && nsr::avmNumber((*control)->get("x")) == 850.,
                  "Late timeline control did not start offstage");
            auto scripts = std::make_shared<nsr::AvmObject>();
            int delayedFrameCalls = 0;
            scripts->set("1", nsr::AvmFunction([&delayedFrameCalls](const std::vector<double> &) {
                return double(++delayedFrameCalls);
            }));
            (*wrapper)->set("__frameScripts", scripts);
            s.advance(1. / s.movie->swf.fps);
            check(nsr::avmNumber((*control)->get("x")) == 850. && delayedFrameCalls == 0,
                  "Late timeline control advanced before its placement age");
            s.advance(1. / s.movie->swf.fps);
            check(nsr::avmNumber((*control)->get("x")) == 150. &&
                      nsr::avmTruthy((*control)->get("visible")) && delayedFrameCalls == 1,
                  "Late timeline control did not animate into its composed onstage position");
        }
        s.open(dir + "/animated-child.swf");
        check(s.playable, "Animated child rejected");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Child frame 0 mismatch");
        check(s.movie->render(1, {650, 550}).pixelColor(210, 110) == QColor(55, 201, 235),
              "Single-frame parent froze child timeline");
        s.open(dir + "/nested-replace-demo.swf");
        check(s.playable && s.movie->swf.frames == 3 && s.movie->timeline.frames[1].isEmpty() &&
                  !s.movie->timeline.frames[2].isEmpty(),
              "Nested replace/remove demo timeline was not parsed");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235) &&
                  s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(24, 34, 52) &&
                  !s.movie->render(2, {650, 550}).isNull(),
              "Nested child failed after parent removal and replacement");
        s.open(dir + "/native-demo.swf");
        check(s.playable && s.compilation.compiled == 2, "Native demo not playable");
        s.speed = 2;
        s.advance(.2);
        check(s.tick == 12, "Speed control does not affect timeline");
        s.paused = true;
        s.advance(.1);
        check(s.tick == 12, "Paused movie advanced");
        s.resolution = {1300, 1100};
        check(s.movie->render(s.tick, s.resolution).size() == QSize(1300, 1100),
              "Resolution mismatch");
        s.scheduleTimer(2., true, [] {});
        QTemporaryDir tmp;
        check(tmp.isValid(), "Temporary directory failure");
        auto state = tmp.path() + "/test.nsstate";
        s.save(state);
        auto data = bytes(state);
        check(!data.contains("bytecode") && !data.contains("compiled"),
              "Save contains compiled data");
        check(QJsonDocument::fromJson(data).object().value("timers").toArray().size() == 1,
              "Save did not serialize pending timer metadata");
        nsr::Session restored;
        restored.restore(state);
        check(restored.tick == s.tick && restored.speed == s.speed &&
                  restored.resolution == s.resolution && restored.paused,
              "State did not round-trip");
        check(restored.compilation.compiled == 2 && restored.compiler->invoke(0, 1, {18.5}) == 42,
              "State restore did not rebuild native code");
        const auto nativeRestoredTick = restored.tick;
        // The compact AVM2 demo is a checked-in, generated SWF fixture. Keep
        // this test independent from Bubble Tanks while exercising script
        // startup, frame advancement, rendering, and state serialization.
        s.open(dir + "/avm2-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "AVM2 demo SWF not playable");
        s.advance(0.1);
        if (s.tick != 6)
            throw std::runtime_error("AVM2 demo timeline did not advance: " +
                                     std::to_string(s.tick));
        s.paused = true;
        auto avm2State = tmp.path() + "/avm2-demo.nsstate";
        s.save(avm2State);
        nsr::Session avm2Restored;
        avm2Restored.restore(avm2State);
        check(avm2Restored.tick == 6 && avm2Restored.playable,
              "AVM2 demo state did not round-trip");
        s.open(dir + "/avm2-startup-listener-demo.swf");
        std::string startupDiagnostic =
            "AVM2 startup-listener fixture did not parse cleanly: playable=" +
            std::to_string(s.playable ? 1 : 0) + " abc=" + std::to_string(s.movie->abc.size());
        if (!s.movie->abc.empty())
            startupDiagnostic += " names=" +
                                 std::to_string(s.movie->abc.front().names.size());
        check(s.playable && s.movie->abc.size() == 1 && s.movie->abc.front().names.size() == 5,
              startupDiagnostic.c_str());
        check(s.movie->abc.front().names.size() == 5 &&
                  s.movie->abc.front().names[2] == "mouseDown" &&
                  s.movie->abc.front().names[3] == "addEventListener" &&
                  s.movie->abc.front().names[4] == "hit" &&
                  std::holds_alternative<std::monostate>(s.avm2GlobalProperty(0, "hit")),
              "AVM2 startup-listener multinames were not decoded");
        s.enqueueInput({"mouse", 100, 100, true});
        s.advance(1.0 / 30.0);
        check(nsr::avmNumber(s.avm2GlobalProperty(0, "hit")) == 42.,
              "SWF startup listener did not receive launcher input");
        s.open(dir + "/avm2-long-demo.swf");
        check(s.playable && s.movie->swf.frames == 24,
              "Long AVM2 corpus fixture was not playable");
        s.advance(0.5);
        check(s.tick > 6 && s.tick < 24 * 6,
              "Long AVM2 timeline did not advance deterministically");
        s.paused = true;
        const auto longState = tmp.path() + "/avm2-long-demo.nsstate";
        const auto longTick = s.tick;
        s.save(longState);
        nsr::Session longRestored;
        longRestored.restore(longState);
        check(longRestored.playable && longRestored.tick == longTick &&
                  longRestored.movie->swf.frames == 24,
              "Long AVM2 corpus save-state did not round-trip");
        s.open(dir + "/avm1-long-demo.swf");
        check(s.playable && s.movie->swf.frames == 1,
              "Long AVM1 corpus fixture was not playable");
        const auto avm1Tick = s.tick;
        s.advance(0.1);
        check(s.tick > avm1Tick, "Long AVM1 action stream did not advance deterministically");
        for (const auto name : {"avm2-demo-fws.swf", "avm2-demo-zws.swf"}) {
            s.open(dir + "/" + name);
            check(s.playable && s.movie->swf.frames == 2,
                  "Compressed AVM2 demo container not playable");
            s.advance(0.1);
            check(s.tick == 6, "Compressed AVM2 demo timeline did not advance");
        }
        s.open(dir + "/avm2-property-exception-demo.swf");
        check(s.playable && s.movie->abc.size() == 1 && s.movie->abc.front().bodies.size() == 1 &&
                  nsr::avmNumber(s.avm2GlobalProperty(0, "value")) == 42.,
              "SWF-backed AVM2 property resolution or caught exception failed");
        s.open(dir + "/avm2-compatibility-alias-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasNet")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasGeom")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasStatus")),
              "SWF-backed portable compatibility alias lookup failed");
        s.open(dir + "/avm2-builtins-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasNet")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasGeom")) &&
                  nsr::avmTruthy(s.avm2GlobalProperty(0, "aliasStatus")),
              "Generated AVM2 built-in compatibility fixture failed");
        s.open(dir + "/avm2-rethrow-demo.swf");
        check(s.playable && nsr::avmTruthy(s.avm2GlobalProperty(0, "rethrow")),
              "SWF-backed nested rethrow handler failed");
        s.open(dir + "/avm2-finally-cleanup-demo.swf");
        check(s.playable && nsr::avmNumber(s.avm2GlobalProperty(0, "cleanup")) == 2.,
              "SWF-backed exception cleanup handler did not run");
        s.open(dir + "/symbolclass-demo.swf");
        check(s.playable && s.movie->documentClass == "DemoRoot" &&
                  s.movie->symbolClasses.value(1) == "ChildRoot",
              "SymbolClass demo metadata was not preserved");
        s.open(dir + "/exportassets-demo.swf");
        check(s.playable && s.movie->exports.value(1) == "rootShape" &&
                  !s.movie->exports.contains(999),
              "ExportAssets linkage metadata was not preserved safely");
        s.open(dir + "/sound-demo.swf");
        check(s.playable && s.movie->sounds.contains(7) && s.movie->sounds[7].samples == 4,
              "Sound demo asset was not decoded");
        s.open(dir + "/sound-adpcm-demo.swf");
        check(s.playable && s.movie->sounds.value(11).format == "ADPCM" &&
                  nsr::audioPayload(s.movie->sounds.value(11)).startsWith("RIFF"),
              "SWF ADPCM sound was not decoded to a playable WAV payload");
        s.open(dir + "/sound-timeline-demo.swf");
        check(s.playable && s.movie->frameSounds.value(0).contains(7) &&
                  s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().data == QByteArray("pcm-stream-block") &&
                  s.movie->streamSounds.front().format == "PCM LE" &&
                  nsr::audioPayload(s.movie->streamSounds.front()).startsWith("RIFF" ) &&
                  std::any_of(s.movie->assets.cbegin(), s.movie->assets.cend(),
                              [](const nsr::Asset &asset) { return asset.kind == "SoundStream"; }),
              "Timeline sound and stream metadata was not retained");
        const auto timelineSoundEvents = s.takeSoundEvents();
        check(std::any_of(timelineSoundEvents.cbegin(), timelineSoundEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.assetId == 7;
                          }),
              "StartSound did not dispatch a timeline sound event");
        s.open(dir + "/sound-stream-adpcm-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().format == "ADPCM" &&
                  nsr::audioPayload(s.movie->streamSounds.front()).startsWith("RIFF"),
              "Streamed SWF ADPCM was not decoded to a playable WAV payload");
        s.open(dir + "/video-stream-demo.swf");
        check(s.playable && s.movie->videoStreams.value(80).width == 16 &&
                  s.movie->videoStreams.value(80).height == 16 &&
                  s.movie->videoStreams.value(80).smoothing &&
                  s.movie->videoFrames.value(80).size() == 1 &&
                  s.movie->videoFrames.value(80).front() == QByteArray("video-frame-payload") &&
                  !s.movie->warnings.join(" ").contains("Tag 60") &&
                  !s.movie->warnings.join(" ").contains("Tag 61"),
              "DefineVideoStream/VideoFrame metadata was not retained safely");
        s.open(dir + "/import-assets2-demo.swf");
        check(s.playable && s.movie->imports.value("local-library.swf").value(81) ==
                                      "ImportedShape" &&
                  !s.movie->warnings.join(" ").contains("Tag 57"),
              "ImportAssets2 linkage metadata was not retained safely");
        s.open(dir + "/sound-stream-mp3-demo.swf");
        check(s.playable && s.movie->streamSounds.size() == 1 &&
                  s.movie->streamSounds.front().format == "MP3" &&
                  s.movie->streamSounds.front().samples == 1152 &&
                  s.movie->streamSounds.front().data ==
                      QByteArray::fromHex("fffb906473747265616d") &&
                  nsr::isPlayableSoundFormat(s.movie->streamSounds.front().format) &&
                  nsr::audioPayload(s.movie->streamSounds.front()) ==
                      s.movie->streamSounds.front().data,
              "Non-PCM streamed audio was not preserved for decoder/backend handoff");
        const auto streamEvents = s.takeSoundEvents();
        check(std::any_of(streamEvents.cbegin(), streamEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.stream;
                          }),
              "Streamed audio did not dispatch a backend playback event");
        nsr::Session soundStateSession;
        soundStateSession.open(dir + "/sound-timeline-demo.swf");
        soundStateSession.pause();
        const auto soundStatePath = tmp.path() + "/timeline-sound.nsstate";
        soundStateSession.save(soundStatePath);
        nsr::Session soundStateRestored;
        soundStateRestored.restore(soundStatePath);
        const auto restoredSoundEvents = soundStateRestored.takeSoundEvents();
        check(std::any_of(restoredSoundEvents.cbegin(), restoredSoundEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.assetId == 7;
                          }),
              "Pending timeline sound event was not restored");
        s.open(dir + "/button-sound-demo.swf");
        check(s.playable && s.movie->buttonSounds.value(2).size() == 4 &&
                  s.movie->buttonSounds.value(2).front() == 7,
              "DefineButtonSound state transitions were not decoded");
        s.takeSoundEvents();
        s.enqueueInput({"mouse", 10, 10, true, 0});
        s.advance(.01);
        const auto buttonSoundEvents = s.takeSoundEvents();
        check(std::any_of(buttonSoundEvents.cbegin(), buttonSoundEvents.cend(),
                          [](const nsr::SoundEvent &event) {
                              return event.action == "start" && event.assetId == 7;
                          }),
              "Button sound transition did not dispatch a sound event");
        s.open(dir + "/bad-button-sound-demo.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("DefineButtonSound"),
              "Malformed DefineButtonSound was accepted without diagnostics");
        s.open(dir + "/sound-multi-demo.swf");
        check(s.playable && s.movie->sounds.size() == 2 && s.movie->sounds[8].format == "PCM LE" &&
                  s.movie->sounds[8].channels == 1 && s.movie->sounds[8].bits == 8 &&
                  s.movie->sounds[9].format == "MP3",
              "Multi-sound demo formats were not preserved");
        s.open(dir + "/sound-unsupported-demo.swf");
        check(s.playable && s.movie->sounds.value(13).format == "codec 4" &&
                  s.movie->sounds.value(13).data.size() == 2,
              "Unsupported sound codec was not classified safely");
        bool badSound = false;
        try {
            s.open(dir + "/bad-sound-demo.swf");
        } catch (...) {
            badSound = true;
        }
        check(badSound, "Malformed sound demo was accepted");
        s.open(dir + "/unsupported-tag-matrix.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("Tag 999") &&
                  s.movie->warnings.size() <= 16,
              "Unsupported tag matrix was not bounded and explicitly diagnosed");
        s.open(dir + "/bad-font4-demo.swf");
        check(!s.playable && s.movie->warnings.join(" ").contains("DefineFont4"),
              "Malformed DefineFont4 was accepted without diagnostics");
        s.open(dir + "/binary-data-demo.swf");
        check(s.playable && s.movie->binaryData.value(42) == QByteArray("embedded-loader-data") &&
                  std::any_of(s.movie->assets.cbegin(), s.movie->assets.cend(),
                              [](const nsr::Asset &asset) { return asset.kind == "BinaryData"; }),
              "DefineBinaryData was not retained as a loader resource");
        s.open(dir + "/timeline-metadata-demo.swf");
        check(s.playable && s.movie->metadata == "<demo version=\"1\"/>" &&
                  s.movie->frameLabels.value(0) == "gameplay" &&
                  s.movie->fontNames.value(5) == "DemoFont" &&
                  s.movie->scalingGrids.value(1).width() > 0 &&
                  s.movie->fontAlignZones.value(1) == QByteArray("align-zones") &&
                  s.movie->textSettings.value(1) == QByteArray("csm-settings") &&
                  s.movie->font4Data.value(9).contains("cff-data"),
              "Timeline metadata and scene/frame labels were not retained");
        s.open(dir + "/producer-debug-metadata-demo.swf");
        check(s.playable && s.movie->productInfo == QByteArray::fromRawData("producer\0version\0", 17) &&
                  s.movie->debugId == QByteArray::fromRawData("\0\1\2\3\4\5\6\7\10\11\12\13\14\15\16\17", 16),
              "ProductInfo/DebugID metadata tags were not retained");
        check(!s.movie->warnings.join(" ").contains("Tag 41") &&
                  !s.movie->warnings.join(" ").contains("Tag 63"),
              "Recognized producer/debug metadata still emitted unsupported-tag diagnostics");
        s.open(dir + "/button-state-record-demo.swf");
        check(s.movie->buttonRecords.value(41).size() == 1 &&
                  (s.movie->buttonRecords.value(41).front().stateFlags & 0x09) == 0x09 &&
                  s.movie->buttonRecords.value(41).front().characterId == 1 &&
                  s.movie->buttonActionRecords.value(41).size() == 1,
              "DefineButton state records or trailing actions were not decoded");
        check(!s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Complete button records still emitted a partial-behavior warning");
        check(s.movie->buttonStateCharacter(41, 1) == 1 &&
                  s.movie->buttonStateCharacter(41, 4) == 1 &&
                  s.movie->buttonHitCharacter(41) == 1,
              "DefineButton state selection did not provide safe up/down/hit fallbacks");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton up-state artwork was not rendered through the state selector");
        s.movie->setButtonVisualState(41, 4);
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton visual state setter did not preserve safe fallback artwork");
        s.movie->setAllButtonVisualStates(2);
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "DefineButton visual state broadcast did not preserve safe fallback artwork");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 41 &&
                  s.movie->buttonAtPoint(0, {10, 10}, {650, 550}) == 0,
              "DefineButton hit-state bounds did not map display coordinates safely");
        s.open(dir + "/button2-filter-record-demo.swf");
        check(s.movie->buttonRecords.value(101).size() == 1 &&
                  s.movie->buttonHitCharacter(101) == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Button2 filter-list state record was not decoded safely");
        s.open(dir + "/button2-unknown-filter-demo.swf");
        check(s.movie->buttonRecords.value(104).size() == 1 &&
                  s.movie->buttonHitCharacter(104) == 1,
              "Button2 unknown filter tail discarded a valid state record");
        s.open(dir + "/button2-filter-overflow-demo.swf");
        check(s.movie->buttonRecords.value(105).size() == 1 &&
                  s.movie->buttonHitCharacter(105) == 1,
              "Button2 filter-list overflow discarded a valid state record");
        s.open(dir + "/button2-color-overflow-demo.swf");
        check(s.movie->buttonRecords.value(106).size() == 1 &&
                  s.movie->buttonHitCharacter(106) == 1,
              "Button2 color-table overflow discarded a valid state record");
        s.open(dir + "/button2-partial-tail-demo.swf");
        check(s.movie->buttonRecords.value(102).size() == 1 &&
                  s.movie->buttonHitCharacter(102) == 1,
              "Button2 valid state was discarded with a malformed trailing record");
        s.open(dir + "/button2-empty-demo.swf");
        check(s.movie->buttonAssets.contains(103) &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Valid empty Button2 placeholder was reported as partial behavior");
        s.open(dir + "/button-state-nested-demo.swf");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 41,
              "Nested DefineButton hit-state bounds did not recurse through sprites");
        s.open(dir + "/button-state-truncated-demo.swf");
        check(s.movie->buttonRecords.value(42).isEmpty() && s.movie->buttonAssets.contains(42),
              "Truncated DefineButton state records were not rejected safely");
        s.open(dir + "/button-state-unterminated-demo.swf");
        check(s.movie->buttonRecords.value(43).size() == 1 &&
                  s.movie->buttonHitCharacter(43) == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Unterminated legacy DefineButton state was discarded");
        s.open(dir + "/display-list-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Display-list demo not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Display-list demo placement was not rendered");
        check(s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(24, 34, 52),
              "Display-list demo removal was not rendered");
        s.open(dir + "/bitmap-suite-demo.swf");
        check(s.playable && s.movie->images.size() == 3,
              "Bitmap suite demo did not load all lossless formats");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Bitmap suite demo did not render");
        s.open(dir + "/clipped-bitmap-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(1).clipDepth == 2 &&
                  s.movie->timeline.frames.front().value(2).id == 10 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped bitmap fixture was not parsed or rendered");
        s.open(dir + "/transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(), "Transform demo not playable");
        const auto transform = s.movie->timeline.frames.front().value(1).matrix;
        check(transform.m11() > 1.9 && transform.m22() > 1.9 && transform.dx() > 49,
              "Transform demo matrix was not decoded");
        check(!s.movie->render(0, {650, 550}).isNull(), "Transform demo did not render");
        s.open(dir + "/placeobject3-demo.swf");
        check(s.playable && s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "PlaceObject3 basic placement was not rendered");
        s.open(dir + "/placeobject3-metadata-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).className == "DemoSprite" &&
                  s.movie->timeline.frames.front().value(1).image &&
                  s.movie->timeline.frames.front().value(1).cacheAsBitmap &&
                  s.movie->timeline.frames.front().value(1).blendMode == 2,
              "PlaceObject3 advanced metadata was not retained");
        s.open(dir + "/placeobject3-visibility-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).surface &&
                  !s.movie->timeline.frames.front().value(1).visible &&
                  s.movie->warnings.join(" ").indexOf("Unknown PlaceObject3 advanced flags") < 0,
              "PlaceObject3 surface/visibility flags were not decoded");
        s.movie->invalidatePlacementCache();
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Placement cache invalidation made the movie unrenderable");
        s.open(dir + "/placeobject3-filter-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).filterCount == 1 &&
                  s.movie->timeline.frames.front().value(1).filterData.size() == 11 &&
                  s.movie->warnings.join(" ").indexOf("Truncated PlaceObject3 filter") < 0,
              "PlaceObject3 filter payload was not retained safely");
        s.open(dir + "/placeobject3-variable-filters-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty() &&
                  s.movie->timeline.frames.front().value(1).filterCount == 2 &&
                  s.movie->timeline.frames.front().value(1).filterData.size() == 47 &&
                  !s.movie->render(0, {650, 550}).isNull() &&
                  s.movie->warnings.join(" ").indexOf("Unsupported PlaceObject3 filter") < 0,
              "PlaceObject3 variable filter payload was not bounded correctly");
        s.open(dir + "/blend-mode-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(2).blendMode == 3 &&
                  s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(51, 71, 51),
              "PlaceObject3 blend mode was not preserved");
        s.open(dir + "/multi-depth-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Multi-depth demo not playable");
        const auto firstDepth = s.movie->render(0, {650, 550});
        const auto secondDepth = s.movie->render(1, {650, 550});
        check(firstDepth.pixelColor(60, 60) == QColor(55, 201, 235) &&
                  firstDepth.pixelColor(260, 60) == QColor(235, 90, 55),
              "Multi-depth demo placements were not rendered");
        check(secondDepth.pixelColor(60, 60) == QColor(24, 34, 52) &&
                  secondDepth.pixelColor(260, 60) == QColor(235, 90, 55),
              "Multi-depth demo selective removal failed");
        s.open(dir + "/alpha-transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(), "Alpha transform demo not playable");
        check(std::abs(s.movie->timeline.frames.front().value(1).alpha - .5) < .01,
              "Alpha transform demo opacity was not decoded");
        s.open(dir + "/color-transform-demo.swf");
        check(s.playable && !s.movie->timeline.frames.empty(),
              "Color transform demo was not playable");
        const auto &colorPlacement = s.movie->timeline.frames.front().value(1);
        check(std::abs(colorPlacement.colorMul.x() - .5) < .01 &&
                  std::abs(colorPlacement.colorMul.y() - 1.) < .01 &&
                  std::abs(colorPlacement.colorAdd.x() - 32.) < .01,
              "RGB color transform was not decoded");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(60, 201, 235),
              "RGB color transform was not applied during rendering");
        s.open(dir + "/gradient-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Gradient fill demo was not playable or renderable");
        s.open(dir + "/clipped-bitmap-fill-demo.swf");
        check(s.playable && s.movie->warnings.join(" ").indexOf("Clipped bitmap") < 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped bitmap fill edge case was not playable");
        s.open(dir + "/gradient-flags-demo.swf");
        check(s.playable && s.movie->warnings.join(" ").indexOf("gradient interpolation") < 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Gradient flag edge case was not playable");
        s.open(dir + "/mask-demo.swf");
        check(s.playable && s.movie->timeline.frames.front().value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Display-list mask demo was not playable or renderable");
        s.open(dir + "/nested-mask-demo.swf");
        check(s.playable && s.movie->sprites.contains(70) &&
                  s.movie->sprites[70].frames.front().value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Nested display-list mask demo was not playable or renderable");
        s.open(dir + "/animated-mask-demo.swf");
        check(s.playable && s.movie->swf.frames == 2 && s.movie->sprites.contains(80) &&
                  s.movie->sprites[80].frames.size() == 2 &&
                  s.movie->sprites[80].frames[0].value(1).clipDepth == 2 &&
                  !s.movie->render(0, {650, 550}).isNull() &&
                  !s.movie->render(1, {650, 550}).isNull(),
              "Animated display-list mask demo was not playable or renderable");
        s.open(dir + "/interaction-display-demo.swf");
        check(s.playable && s.movie->sprites.contains(90) &&
                  s.movie->sprites[90].frames.front().value(1).clipDepth == 2 &&
                  s.movie->sprites[90].frames.front().value(1).matrix.m11() > 1.9 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Combined interaction display fixture was not parsed or rendered");
        s.open(dir + "/morph-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation"),
              "Morph-shape limitation was not reported deterministically");
        s.open(dir + "/bad-abc-demo.swf");
        check(!s.playable && s.paused && !s.movie->warnings.isEmpty(),
              "Malformed ABC demo was accepted as playable");
        s.open(dir + "/avm1-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Unsupported frame-script action"),
              "AVM1 demo was not rejected explicitly");
        s.open(dir + "/frame-script-demo.swf");
        check(s.playable && s.tick == 1 && !s.paused,
              "Supported frame script did not execute at startup");
        s.open(dir + "/init-action-demo.swf");
        check(s.playable && s.movie->initActions.contains(3) && s.paused &&
                  s.pauseReason == nsr::PauseReason::Game &&
                  !s.movie->warnings.join(" ").contains("Button scripts"),
              "DoInitAction startup behavior was not executed or was misclassified");
        const auto activationCopy = nsr::Movie::decodeActionRecords(
            QByteArray::fromHex("96060000434f505900960b0000414354495641544544001c1d00"));
        check(s.executeActionRecords(activationCopy) &&
                  std::holds_alternative<bool>(s.avm1GlobalProperty("COPY")) &&
                  std::get<bool>(s.avm1GlobalProperty("COPY")),
              "AVM1 ACTIVATED global was not readable through GetVariable/SetVariable");
        s.open(dir + "/empty-timeline-demo.swf");
        check(s.playable && s.movie->shapes.empty(), "Empty timeline demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(12, 34, 56),
              "Empty timeline background was not rendered");
        bool badPlacement = false;
        try {
            s.open(dir + "/bad-placement-demo.swf");
        } catch (...) {
            badPlacement = true;
        }
        check(badPlacement, "Truncated placement demo was accepted");
        s.open(dir + "/morph-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation"),
              "Morph demo was not classified as unsupported");
        s.open(dir + "/morph-interpolate-demo.swf");
        check(!s.movie->morphEdges.value(14).first.isEmpty() &&
                  s.movie->morphEdges.value(14).first.size() ==
                      s.movie->morphEdges.value(14).second.size() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Morph edge pairs were not decoded");
        s.open(dir + "/morph-multiple-fills-demo.swf");
        check(s.movie->morphEdges.value(18).first.size() >= 3 &&
                  s.movie->warnings.join(" ").indexOf("additional fill styles") < 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Multiple morph fill styles were not consumed safely");
        s.open(dir + "/morph-styled-demo.swf");
        check(s.movie->morphEdges.value(15).first.size() >= 3 &&
                  s.movie->morphEdges.value(15).first.size() ==
                      s.movie->morphEdges.value(15).second.size(),
              "Styled morph edge pairs were not retained");
        check(s.movie->morphFillColors.contains(15),
              "Styled morph fill colors were not retained");
        check(s.movie->morphEdgeStyles.contains(15) &&
                  !s.movie->morphEdgeStyles.value(15).first.isEmpty() &&
                  s.movie->morphEdgeStyles.value(15).first.front() == 1 &&
                  s.movie->morphFillPalettes.value(15).first.size() == 1,
              "Morph edge fill-style selections were not retained");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Styled morph render failed");
        s.open(dir + "/morph-gradient-demo.swf");
        check(s.movie->morphEdges.value(16).first.size() >= 3 &&
                  s.movie->morphFillColors.contains(16),
              "Gradient morph styles were not decoded");
        s.open(dir + "/morph-unequal-open-demo.swf");
        check(s.movie->morphEdges.value(17).first.size() ==
                      s.movie->morphEdges.value(17).second.size() &&
                  s.movie->morphEdges.value(17).first.size() >= 6 &&
                  s.movie->morphEdges.value(17).first.front() == QPointF(0, 0) &&
                  s.movie->morphEdges.value(17).first.back() == QPointF(0, 800) &&
                  s.movie->morphEdges.value(17).second.front() == QPointF(0, 0) &&
                  s.movie->morphEdges.value(17).second.back() == QPointF(-200, 300) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Unequal/open morph edge topology was not resampled");
        s.open(dir + "/morph-gradient-clipped-demo.swf");
        check(s.movie->morphFillColors.contains(16) &&
                  s.movie->timeline.frames.front().value(1).clipDepth == 3 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped gradient morph fixture was not parsed or rendered");
        s.open(dir + "/morph-bitmap-clipped-demo.swf");
        check(s.movie->morphBitmapStyles.contains(19) &&
                  s.movie->morphBitmapStyles.value(19).bitmap == 30 &&
                  s.movie->timeline.frames.front().value(1).clipDepth == 3 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Clipped bitmap morph fixture was not parsed or rendered");
        s.open(dir + "/morph-mixed-bitmap-gradient-demo.swf");
        check(s.movie->morphBitmapPalettes.value(25).size() == 1 &&
                  s.movie->morphFillPalettes.value(25).first.size() == 2 &&
                  s.movie->morphEdgeStyles.value(25).first.front() == 2 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Mixed bitmap/gradient morph styles were not bounded or rendered");
        s.open(dir + "/morph-unsupported-fill-demo.swf");
        check(s.playable && s.movie->morphFillPalettes.contains(20) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Unsupported morph fill style did not use a bounded fallback palette");
        s.open(dir + "/morph-recoverable-edge-demo.swf");
        check(s.movie->morphEdges.value(26).first.size() >= 3 &&
                  s.movie->morphEdges.value(26).first.size() ==
                      s.movie->morphEdges.value(26).second.size() &&
                  s.movie->assets.back().detail == "interpolated styled edges",
              "Recoverable morph edge padding was not decoded as a contour");
        s.open(dir + "/morph-malformed-edge-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Morph-shape interpolation unavailable") &&
                  s.movie->morphBounds.contains(20) &&
                  s.movie->assets.back().detail == "bounds fallback",
              "Malformed morph edge offset was not diagnosed safely");
        s.open(dir + "/interactive-placeholder-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Button behavior") &&
                  s.movie->warnings.join(" ").contains("EditText rendering"),
              "Interactive placeholder demo was not classified correctly");
        check(!s.movie->buttonAssets.isEmpty() &&
                  s.movie->buttonActions.contains(*s.movie->buttonAssets.cbegin()) &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin()).size() == 2 &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin())[0].opcode == 6 &&
                  s.movie->buttonActionRecords.value(*s.movie->buttonAssets.cbegin())[1].opcode == 7,
              "Button action records were not preserved");
        // Bubble Tanks is an optional, proprietary demo asset. When it is
        // present in the repository's SWFs directory, exercise the same
        // launcher-facing path used by the worker: title rendering, menu
        // input dispatch, pause/restart, and a paused save state. CI and
        // source distributions without the game still run the rest of the
        // deterministic fixture suite.
        {
            const auto repoRoot = QDir(dir).absoluteFilePath("../..");
            const QStringList bubbleCandidates = {
                QDir(repoRoot).filePath("SWF GAMES/Bubble Tanks/bubble-tanks-tower-d-13734.swf"),
                QDir(repoRoot).filePath("SWFs/bubble-tanks-tower-d-13734.swf")};
            const auto bubblePath = std::find_if(
                bubbleCandidates.cbegin(), bubbleCandidates.cend(),
                [](const QString &candidate) { return QFile::exists(candidate); });
            const auto bubbleLog = nsr::Logger::global().scoped("tests.bubble");
            const auto bubbleLogPath = qEnvironmentVariable("NSR_TEST_LOG");
            if (!bubbleLogPath.isEmpty())
                bubbleLog.setFile(bubbleLogPath.toStdString());
            bubbleLog.debug("candidate=" + (bubblePath == bubbleCandidates.cend()
                                                  ? QString("<none>")
                                                  : *bubblePath)
                                .toStdString() +
                            " exists=" + std::to_string(bubblePath != bubbleCandidates.cend() ? 1 : 0));
            if (bubblePath != bubbleCandidates.cend()) {
                nsr::Session bubble;
                bubble.open(*bubblePath);
                bubbleLog.info("opened Bubble Tanks SWF");
                const auto externalValue = bubble.avm2GlobalProperty(0, "ExternalInterface");
                const auto external = std::get_if<nsr::AvmObjectPtr>(&externalValue);
                check(external && *external && !nsr::avmTruthy((*external)->get("available")) &&
                          std::holds_alternative<nsr::AvmFunction>((*external)->get("call")),
                      "Bubble Tanks offline ExternalInterface fallback was not installed");
                bubbleLog.debug("stage value index=" +
                                std::to_string(bubble.avm2GlobalProperty(0, "stage").index()) +
                                " root value index=" +
                                std::to_string(bubble.avm2GlobalProperty(0, "root").index()));
                const auto stageValue = bubble.avm2GlobalProperty(0, "stage");
                if (const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
                    stage && *stage)
                    bubbleLog.debug("stage properties=" + (*stage)->propertyNames().join(',').toStdString() +
                                    " children=" + std::to_string((*stage)->childCount()));
                if (const auto stage = std::get_if<nsr::AvmObjectPtr>(&stageValue);
                    stage && *stage) {
                    const auto rootValueForBinding = bubble.avm2GlobalProperty(0, "root");
                    const auto rootForBinding = std::get_if<nsr::AvmObjectPtr>(&rootValueForBinding);
                    nsr::AvmObjectPtr child;
                    size_t offlineChildCount = 0;
                    if (rootForBinding && *rootForBinding)
                        for (size_t i = 0; i < (*rootForBinding)->childCount(); ++i) {
                            const auto candidate = (*rootForBinding)->childAt(i);
                            if (!candidate)
                                continue;
                            if (nsr::avmTruthy(candidate->get("__offlineService")))
                                ++offlineChildCount;
                            if (nsr::avmNumber(candidate->get("characterId")) == 1982.)
                                child = candidate;
                        }
                    const auto rootParentValue = rootForBinding && *rootForBinding
                                                     ? (*rootForBinding)->get("parent")
                                                     : nsr::AvmValue{};
                    const auto rootParent = std::get_if<nsr::AvmObjectPtr>(&rootParentValue);
                    check(rootForBinding && *rootForBinding &&
                              rootParent && *rootParent == *stage,
                          "Bubble Tanks document root was not attached to Stage");
                    check(rootForBinding && *rootForBinding && (*rootForBinding)->childCount() >= 4 &&
                              offlineChildCount == 0,
                          "Bubble Tanks offline service placeholders leaked into the document display tree");
                    check(child && nsr::avmNumber(child->get("characterId")) == 1982,
                          "Bubble Tanks bound timeline child was not attached to document root");
                    nsr::AvmObjectPtr nestedMainMenu;
                    for (size_t i = 0; child && i < child->childCount(); ++i) {
                        const auto nested = child->childAt(i);
                        if (nested && nsr::avmNumber(nested->get("characterId")) == 504.)
                            nestedMainMenu = nested;
                    }
                    check(nestedMainMenu && nestedMainMenu->type() &&
                              nestedMainMenu->type()->metadata().name == "MainMenu",
                          "Bubble Tanks nested MainMenu symbol was not constructed");
                    const auto buttonValue = nestedMainMenu ? nestedMainMenu->get("_-C6") : nsr::AvmValue{};
                    const auto button = std::get_if<nsr::AvmObjectPtr>(&buttonValue);
                    const auto innerValue = button && *button ? (*button)->get("inner_mc") : nsr::AvmValue{};
                    const auto inner = std::get_if<nsr::AvmObjectPtr>(&innerValue);
                    check(button && *button && inner && *inner && (*inner)->contains("rollover_txt"),
                          "Bubble Tanks named MainMenu timeline children were not bound");
                    nsr::AvmObjectPtr developerButton;
                    std::function<void(const nsr::AvmObjectPtr &)> findDeveloperButton;
                    findDeveloperButton = [&](const nsr::AvmObjectPtr &object) {
                        if (!object || developerButton)
                            return;
                        if (nsr::avmNumber(object->get("characterId")) == 487.) {
                            developerButton = object;
                            return;
                        }
                        for (size_t i = 0; i < object->childCount(); ++i)
                            findDeveloperButton(object->childAt(i));
                    };
                    findDeveloperButton(nestedMainMenu);
                    check(developerButton && nsr::avmNumber(developerButton->get("width")) > 0. &&
                              nsr::avmNumber(developerButton->get("height")) > 0.,
                          "Bubble Tanks nested listener target did not receive character bounds");
                    check(child && child->contains("addChild") && rootForBinding &&
                              (*rootForBinding)->contains("addChild"),
                          "Bubble Tanks document display objects did not expose receiver-local child APIs");
                    const auto hitTest = child ? child->get("hitTestPoint") : nsr::AvmValue{};
                    const auto hit = std::get_if<nsr::AvmFunction>(&hitTest);
                    check(hit && (*hit)({10., 10.}) != 0.,
                          "Bubble Tanks bound timeline child did not expose hit-test ownership");
                    check(hit && (*hit)({325., 275.}) != 0. && (*hit)({900., 900.}) == 0.,
                          "Bubble Tanks display-tree collision bounds were not deterministic");
                    const auto frameScriptsValue = child ? child->get("__frameScripts") : nsr::AvmValue{};
                    const auto frameScripts = std::get_if<nsr::AvmObjectPtr>(&frameScriptsValue);
                    bubbleLog.debug("bound child properties=" +
                                    (child ? child->propertyNames().join(',') : QString("<none>")).toStdString());
                    bubbleLog.debug("frame script properties=" +
                                    (frameScripts && *frameScripts ? (*frameScripts)->propertyNames().join(',')
                                                                    : QString("<none>")).toStdString());
                    check(child->contains("frame1") && child->contains("frame2") && frameScripts &&
                              *frameScripts && (*frameScripts)->contains("0") &&
                              (*frameScripts)->contains("1"),
                          "Bubble Tanks frame callbacks were not bound or registered");
                    bubble.advance(4.0 / bubble.movie->swf.fps);
                    check(!nsr::avmTruthy((*rootForBinding)->get("playing")) &&
                              nsr::avmNumber((*rootForBinding)->get("currentFrame")) == 1.,
                          "Bubble Tanks root stop was bypassed during offline startup");
                    check(!nsr::avmTruthy(nestedMainMenu->get("__timelinePlaced")) &&
                              !nestedMainMenu->onStage(),
                          "Bubble Tanks menu child was placed before its stopped parent timeline reached birth");
                    // A separate manual resume is diagnostic only: it exercises
                    // display-list content beyond the authored root stop while
                    // keeping the normal startup assertion above intact.
                    nsr::avmCall((*rootForBinding)->get("play"), {});
                    nsr::avmCall(child->get("play"), {});
                    bubble.advance(4.0 / bubble.movie->swf.fps);
                    check(nsr::avmTruthy(nestedMainMenu->get("__timelinePlaced")) &&
                              nestedMainMenu->onStage(),
                          "Bubble Tanks menu child did not enter Stage after diagnostic root resume");
                    nsr::AvmObjectPtr stoppedTimelineParent;
                    nsr::AvmObjectPtr independentTimelineChild;
                    std::function<void(const nsr::AvmObjectPtr &, const nsr::AvmObjectPtr &)> findIndependentChild;
                    findIndependentChild = [&](const nsr::AvmObjectPtr &object,
                                               const nsr::AvmObjectPtr &parent) {
                        if (!object || independentTimelineChild)
                            return;
                        const auto id = nsr::avmNumber(object->get("characterId"));
                        if (id == 450.) {
                            independentTimelineChild = object;
                            stoppedTimelineParent = parent;
                            return;
                        }
                        for (size_t i = 0; i < object->childCount(); ++i)
                            findIndependentChild(object->childAt(i), object);
                    };
                    findIndependentChild(child, {});
                    check(stoppedTimelineParent && independentTimelineChild &&
                              !nsr::avmTruthy(stoppedTimelineParent->get("playing")) &&
                              nsr::avmTruthy(independentTimelineChild->get("playing")),
                          "Bubble Tanks independent child-playhead probe did not find the expected stopped parent");
                    const auto independentStartFrame =
                        nsr::avmNumber(independentTimelineChild->get("currentFrame"));
                    for (int frame = 0; frame < 4; ++frame)
                        bubble.advance(1.0 / bubble.movie->swf.fps);
                    check(nsr::avmNumber(independentTimelineChild->get("currentFrame")) !=
                              independentStartFrame,
                          "Bubble Tanks playing child froze while its parent MovieClip was stopped");
                    bubbleLog.debug("bound timeline child characterId=1982 hit-test=true");
                }
                const auto rootValue = bubble.avm2GlobalProperty(0, "root");
                if (const auto root = std::get_if<nsr::AvmObjectPtr>(&rootValue);
                    root && *root) {
                    bubbleLog.debug("root properties=" + (*root)->propertyNames().join(',').toStdString() +
                                    " children=" + std::to_string((*root)->childCount()) +
                                    " currentFrame=" + std::to_string(nsr::avmNumber((*root)->get("currentFrame"))));
                    for (const auto &name : (*root)->propertyNames()) {
                        const auto value = (*root)->get(name);
                        if (std::holds_alternative<double>(value) ||
                            std::holds_alternative<QString>(value))
                            bubbleLog.debug("root." + name.toStdString() + "=" +
                                            nsr::avmString(value).toStdString());
                    }
                }
                check(bubble.movie && bubble.playable, "Bubble Tanks did not open as playable");
                check(bubble.compilation.rejected < int(bubble.movie->abc.front().bodies.size()),
                      "Bubble Tanks compatibility regression rejected every method");
                check(bubble.compilation.rejected <= 4390,
                      "Bubble Tanks rejected-method count regressed");
                const auto coverage = bubble.compilation.coverageReport();
                check(bubble.compilation.rejected == 0 ||
                          std::any_of(coverage.cbegin(), coverage.cend(),
                                      [](const QString &line) { return line.startsWith("class:"); }),
                      "Bubble Tanks AVM2 rejection coverage was not reported");
                check(std::all_of(coverage.cbegin(), coverage.cend(), [](const QString &line) {
                          return line.startsWith("class:") || line.startsWith("error:") ||
                                 line.startsWith("opcode:");
                      }),
                      "Bubble Tanks rejection coverage contains an ungrouped diagnostic");
                check(std::none_of(coverage.cbegin(), coverage.cend(), [](const QString &line) {
                          return line.startsWith("error:Unsupported opcode 0x10") ||
                                 line.startsWith("error:Unsupported opcode 0x46") ||
                                 line.startsWith("error:Unsupported opcode 0x5D") ||
                                 line.startsWith("error:Unsupported opcode 0x5d") ||
                                 line.startsWith("error:Unsupported opcode 0x60") ||
                                 line.startsWith("error:Unsupported opcode 0x66");
                      }),
                      "Bubble Tanks property and branch methods were still rejected");
                const auto title = bubble.movie->render(bubble.tick, bubble.resolution);
                check(!title.isNull() && title.size() == bubble.resolution,
                      "Bubble Tanks title screen did not render");
                for (uint64_t probeTick : {uint64_t(0), uint64_t(25), uint64_t(50),
                                           uint64_t(75), uint64_t(100), uint64_t(150),
                                           uint64_t(200)}) {
                    const auto frame = bubble.movie->render(probeTick, bubble.resolution);
                    bubbleLog.debug("timeline frame probe tick=" + std::to_string(probeTick) +
                                    " digest=" +
                                    QCryptographicHash::hash(
                                        QByteArrayView(reinterpret_cast<const char *>(frame.constBits()),
                                                       frame.sizeInBytes()),
                                        QCryptographicHash::Sha256)
                                        .toHex()
                                        .toStdString());
                }
                bubble.enqueueInput({"mouse", 325, 275, true});
                bubble.enqueueInput({"mouse", 325, 275, false});
                bubble.advance(1.0 / 50.0);
                check(bubble.takeInput().empty(), "Bubble Tanks menu input was not consumed");
                for (int frame = 0; frame < 10; ++frame)
                    bubble.advance(1.0 / 50.0);
                check(!bubble.movie->render(bubble.tick, bubble.resolution).isNull() &&
                          !bubble.movie->sounds.isEmpty(),
                      "Bubble Tanks gameplay checkpoint did not advance or expose sound assets");
                const auto gameplayTick = bubble.tick;
                const auto gameplayImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("gameplay checkpoint tick=" + std::to_string(gameplayTick));
                bubble.enqueueInput({"key:RIGHT", 0, 0, true});
                bubble.enqueueInput({"key:RIGHT", 0, 0, false});
                bubble.enqueueInput({"mouse", 460, 300, true});
                bubble.enqueueInput({"mouse", 460, 300, false});
                bubble.advance(4.0 / 50.0);
                const auto movementImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("movement/shooting checkpoint tick=" + std::to_string(bubble.tick));
                check(bubble.tick > gameplayTick && bubble.takeInput().empty() &&
                          !movementImage.isNull(),
                      "Bubble Tanks gameplay movement/shooting input checkpoint failed");
                // Drive repeated shots and movement through a target area. The
                // collision checkpoint is intentionally launcher-facing: it
                // must advance the game, alter the rendered state, and remain
                // safe when the target is hit or missed by the fallback hit test.
                const auto collisionStart = bubble.tick;
                const auto collisionStartTime = std::chrono::steady_clock::now();
                for (int frame = 0; frame < 75; ++frame) {
                    if ((frame % 5) == 0) {
                        bubble.enqueueInput({"mouse", 500, 300, true});
                        bubble.enqueueInput({"mouse", 500, 300, false});
                    }
                    bubble.enqueueInput({"key:RIGHT", 0, 0, true});
                    bubble.advance(1.0 / 50.0);
                }
                const auto collisionImage = bubble.movie->render(bubble.tick, bubble.resolution);
                const auto collisionElapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                                   std::chrono::steady_clock::now() -
                                                   collisionStartTime)
                                                   .count();
                bubbleLog.debug("collision safety checkpoint tick=" + std::to_string(bubble.tick));
                bubbleLog.debug("collision frame batch elapsed=" +
                                std::to_string(collisionElapsed) + "us");
                check(bubble.tick > collisionStart && !collisionImage.isNull() &&
                          collisionImage != movementImage && bubble.takeInput().empty(),
                      "Bubble Tanks collision checkpoint did not advance safely");
                // A longer run crosses the stage clock and must preserve a
                // renderable, progressing scene even when a full stage script
                // is not available to the native runtime yet.
                const auto transitionStart = bubble.tick;
                for (int frame = 0; frame < 150; ++frame)
                    bubble.advance(1.0 / 50.0);
                const auto transitionImage = bubble.movie->render(bubble.tick, bubble.resolution);
                bubbleLog.debug("stage clock checkpoint tick=" + std::to_string(bubble.tick));
                check(bubble.tick > transitionStart && !transitionImage.isNull(),
                      "Bubble Tanks stage-transition checkpoint did not progress");
                bubble.pause(nsr::PauseReason::Game);
                const auto stageFrame = bubble.tick;
                const auto statePath = QDir(repoRoot).filePath(".bubble-tanks-test.nsstate");
                bubble.save(statePath);
                check(bytes(statePath).size() > 4 * 1024 * 1024,
                      "Bubble Tanks snapshot no longer exercises the large-state restore limit");
                nsr::Session bubbleRestored;
                bubbleRestored.restore(statePath);
                check(bubbleRestored.paused && bubbleRestored.pauseReason == nsr::PauseReason::Game &&
                          bubbleRestored.tick == stageFrame &&
                          !bubbleRestored.movie->render(bubbleRestored.tick, bubbleRestored.resolution).isNull(),
                      "Bubble Tanks progress save state did not restore");
                QFile::remove(statePath);
                // Restarting the current stage is represented by returning to
                // the first timeline frame when no ActionScript label is
                // available. This also verifies that the title/game display
                // remains renderable after a restart operation.
                bubble.tick = 0;
                bubble.resume();
                check(!bubble.movie->render(bubble.tick, bubble.resolution).isNull(),
                      "Bubble Tanks stage restart render failed");
            }
            if (!bubbleLogPath.isEmpty())
                bubbleLog.closeFile();
        }
        s.open(dir + "/clip-action-demo.swf");
        check(s.movie->clipActions.contains(1) &&
                  s.movie->clipActionRecords.value(1).size() == 1 &&
                  s.movie->clipActionRecords.value(1).front().opcode == 6,
              "ClipAction payload was not preserved");
        s.open(dir + "/clip-action-short-flags-demo.swf");
        check(s.movie->clipActionRecords.value(1).size() == 1 &&
                  s.movie->clipActionRecords.value(1).front().opcode == 6,
              "Legacy short ClipAction flags were not decoded");
        s.open(dir + "/clip-action-truncated-tail-demo.swf");
        check(s.movie->clipActionRecords.value(1).size() == 1 &&
                  s.movie->clipActionRecords.value(1).front().opcode == 4,
              "Valid ClipAction handlers were discarded with a truncated tail");
        {
            const auto records = nsr::Movie::decodeActionRecords(QByteArray::fromHex("06079902000100"));
            check(records.size() == 3 && records[0].opcode == 6 && records[1].opcode == 7 &&
                      records[2].opcode == 0x99 && records[2].offset == 2,
                  "ActionRecord decoder did not preserve offsets and short actions");
            bool malformed = false;
            try {
                nsr::Movie::decodeActionRecords(QByteArray::fromHex("990200"));
            } catch (...) {
                malformed = true;
            }
            check(malformed, "Malformed ActionRecord payload was accepted");
            nsr::Session actionSession;
            actionSession.tick = 3;
            const auto navigation = nsr::Movie::decodeActionRecords(QByteArray::fromHex("0604"));
            check(actionSession.executeActionRecords(navigation) && actionSession.tick == 4 &&
                      !actionSession.paused,
                  "Decoded AVM1 navigation actions did not execute outside frame scripts");
            const auto reserved = nsr::Movie::decodeActionRecords(QByteArray::fromHex("0100"));
            check(actionSession.executeActionRecords(reserved),
                  "Reserved AVM1 button no-op action aborted input processing");
            check(actionSession.executeActionRecords({
                      nsr::ActionRecord{0x83, QByteArrayLiteral("https://example.invalid\0")},
                      nsr::ActionRecord{0x8b, QByteArrayLiteral("_blank\0")},
                      nsr::ActionRecord{0x8a, QByteArrayLiteral("\0\0\0")},
                      nsr::ActionRecord{0x8d, QByteArrayLiteral("\0")}}),
                  "Offline AVM1 navigation/network synchronization actions were rejected");
            nsr::ActionRecord pushNumber{0x96, QByteArray::fromHex("072a000000")};
            nsr::ActionRecord storeRegister{0x87, QByteArray::fromHex("03")};
            nsr::ActionRecord pushName{0x96, QByteArrayLiteral("\0REG\0")};
            nsr::ActionRecord pushRegister{0x96, QByteArray::fromHex("0403")};
            nsr::ActionRecord setVariable{0x1d, QByteArray{}};
            check(actionSession.executeActionRecords(
                      {pushNumber, storeRegister, pushName, pushRegister, setVariable}) &&
                      nsr::avmNumber(actionSession.avm1GlobalProperty("REG")) == 42.,
                  "AVM1 StoreRegister/Push register actions were rejected");
        }
        s.open(dir + "/text-placeholder-demo.swf");
        check(!s.movie->textContent.value(30).isEmpty() &&
                  s.movie->textContent.value(30) == "Static Demo" &&
                  !s.movie->warnings.join(" ").contains("Static text rendering") &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Static DefineText fallback rendering or diagnostics failed");
        s.open(dir + "/embedded-font-text-demo.swf");
        check(s.movie->fontGlyphPaths.value(50).size() == 1 &&
                  s.movie->fontGlyphCodes.value(50).value(0) == 65 &&
                  s.movie->textGlyphs.value(51).value(0) == 0 &&
                  s.movie->textFontHeights.value(51) > 0. &&
                  s.movie->textAdvances.value(51).size() == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Embedded DefineFont2 glyph outlines were not mapped into DefineText");
        s.open(dir + "/embedded-font-wide-demo.swf");
        check(s.movie->fontGlyphPaths.value(52).size() == 2 &&
                  s.movie->fontGlyphCodes.value(52).value(0) == 65 &&
                  s.movie->fontGlyphCodes.value(52).value(1) == 66 &&
                  s.movie->textGlyphs.value(53).size() == 2 &&
                  s.movie->textGlyphs.value(53).value(1) == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Wide DefineFont2 tables or multi-glyph DefineText mapping failed");
        s.open(dir + "/embedded-font-legacy-demo.swf");
        check(s.movie->fontGlyphPaths.value(60).size() == 1 &&
                  s.movie->fontGlyphCodes.value(60).value(0) == 65 &&
                  s.movie->textGlyphs.value(61).value(0) == 0 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Legacy DefineFont glyph outline mapping failed");
        s.open(dir + "/embedded-font-late-definition-demo.swf");
        check(s.movie->fontGlyphCodes.value(50).value(0) == 65 &&
                  s.movie->textContent.value(51) == "A" &&
                  !s.movie->textContent.value(51).contains(QChar(0x25a1)) &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "DefineText preceding its embedded font was not resolved after parsing");
        s.open(dir + "/text-truncated-fallback-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Truncated DefineText did not use bounded fallback rendering");
        s.open(dir + "/embedded-font-alternate-offset-demo.swf");
        check(s.movie->fontGlyphPaths.value(54).size() == 1 &&
                  !s.movie->fontGlyphPaths.value(54).value(0).isEmpty() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Alternate DefineFont2 glyph offset convention was not recovered");
        s.open(dir + "/embedded-font-malformed-demo.swf");
        check(!s.playable && s.paused && s.movie->warnings.join(" ").contains("invalid DefineFont offset"),
              "Malformed DefineFont offset table was not diagnosed safely");
        s.open(dir + "/embedded-font-missing-glyph-demo.swf");
        check(s.movie->textGlyphs.value(63).value(0) == 1 &&
                  s.movie->textContent.value(63).contains(QChar(0x25a1)) &&
                  !s.movie->fontGlyphPaths.value(50).value(1).isEmpty() &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Missing embedded font glyph was not replaced safely");
        s.open(dir + "/edit-text-demo.swf");
        check(s.movie->textContent.value(31) == "Bubble Tanks" &&
                  !s.movie->warnings.join(" ").contains("EditText rendering"),
              "Editable text fixture content was not extracted");
        check(s.movie->editableTextAtPoint(0, {110, 110}, {650, 550}) == 31,
              "Editable text bounds were not available for hit testing");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.0);
        s.enqueueInput({"key:33", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Bubble Tanks!",
              "Editable text did not accept printable focused input");
        s.enqueueInput({"key:8", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Bubble Tanks",
              "Editable text backspace did not update content");
        s.enqueueInput({"key:37", 0, 0, true});
        s.enqueueInput({"key:8", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Bubble Tans",
              "Editable text cursor navigation did not affect backspace");
        s.enqueueInput({"key:35", 0, 0, true});
        s.enqueueInput({"key:45", 0, 0, true});
        s.enqueueInput({"key:33", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Bubble Tans!",
              "Editable text insert mode did not overwrite at the cursor");
        s.enqueueInput({"key:36", 0, 0, true});
        s.enqueueInput({"key:39", 0, 0, true, 0x02000000});
        s.enqueueInput({"key:89", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Yubble Tans!",
              "Editable text Shift selection did not replace the selected range");
        s.enqueueInput({"key:65", 0, 0, true, 0x04000000});
        s.enqueueInput({"key:88", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "X",
              "Editable text select-all replacement did not update content");
        s.enqueueInput({"key:13", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31).isEmpty(),
              "Editable text Enter did not submit and clear the field");
        check(s.movie->takeEditableSubmission() == "X",
              "Editable text submission was not retained for runtime consumers");
        s.open(dir + "/edit-text-demo.swf");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.enqueueInput({"text:é界", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(31) == "Bubble Tanksé界",
              "Editable text payload input did not preserve Unicode content");
        s.open(dir + "/edit-text-multiline-demo.swf");
        check(s.movie->editableTextMultiline.value(32),
              "Multiline DefineEditText flag was not decoded");
        s.resume();
        s.movie->setEditableTextTarget(32);
        check(s.movie->applyEditableKey(13), "Multiline DefineEditText rejected Enter");
        check(s.movie->textContent.value(32) == "Line\n",
              "Multiline DefineEditText did not insert a newline on Enter");
        s.open(dir + "/edit-text-focus-demo.swf");
        s.resume();
        s.movie->setEditableTextTarget(33);
        s.enqueueInput({"key:9", 0, 0, true});
        s.advance(0.0);
        check(s.movie->editableTextTargetId() == 34,
              "Tab did not advance editable focus in placement order");
        s.enqueueInput({"key:9", 0, 0, true, 0x02000000});
        s.advance(0.0);
        check(s.movie->editableTextTargetId() == 33,
              "Shift+Tab did not reverse editable focus");
        s.enqueueInput({"key:88", 0, 0, true});
        s.advance(0.0);
        check(s.movie->textContent.value(33) == "FirstX",
              "Keyboard input did not follow the focused editable field");
        s.open(dir + "/edit-text-flags-demo.swf");
        check(s.movie->editableTextPassword.value(35) && s.movie->editableTextReadOnly.value(36) &&
                  s.movie->editableTextMaxLength.value(36) == 3 &&
                  s.movie->editableTextDisplayValue(35).count(QChar(0x2022)) == 6,
              "DefineEditText password/read-only/max-length flags were not retained");
        s.movie->setEditableTextTarget(36);
        check(!s.movie->applyEditableText("X"), "Read-only EditText accepted text input");
        s.movie->setEditableTextTarget(35);
        check(s.movie->applyEditableText("X"), "Password EditText rejected text input");
        check(s.movie->editableTextDisplayValue(35).count(QChar(0x2022)) == 7,
              "Password EditText display value was not masked");
        check(!s.movie->render(0, {650, 550}).isNull(),
              "Password EditText fixture did not render");
        s.open(dir + "/event-display-demo.swf");
        check(s.movie->buttonActionRecords.value(40).size() == 1 &&
                  !s.movie->render(0, {650, 550}).isNull(),
              "Event display fixture was not parsed or rendered");
        s.open(dir + "/input-clip-event-demo.swf");
        check(!s.playable && s.paused && s.movie->clipActionSets.value(1).size() == 3 &&
                  !s.movie->warnings.join(" ").contains("condition filtering is not implemented"),
              "Input ClipAction fixture was not parsed");
        s.resume();
        s.enqueueInput({"key:65", 0, 0, true});
        s.advance(0.0);
        check(s.tick == 2 && s.takeInput().empty(),
              "Queued keyboard input did not execute repeated SWF ClipActions");
        s.enqueueInput({"key:65", 0, 0, true});
        s.advance(0.0);
        check(s.tick == 4, "Repeated keyboard input did not remain deterministic");
        s.enqueueInput({"key:65", 0, 0, false});
        s.advance(0.0);
        check(s.tick == 3, "Keyboard release did not execute the SWF key-up action");
        s.open(dir + "/button-input-event-demo.swf");
        check(s.playable && !s.paused && s.movie->buttonActionSets.value(23).size() == 1 &&
                  !s.movie->warnings.join(" ").contains("Button behavior is partially implemented"),
              "Button input fixture was not parsed");
        s.resume();
        s.enqueueInput({"mouse", 10, 10, true});
        s.advance(0.0);
        check(s.tick == 1 && s.takeInput().empty(),
              "Queued mouse input did not execute the SWF button action");
        s.open(dir + "/button2-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(22).isEmpty() &&
                  (s.movie->buttonActionSets.value(22).front().eventFlags & 8u),
              "DefineButton2 condition mask was not decoded");
        s.open(dir + "/button2-key-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(24).isEmpty() &&
                  (s.movie->buttonActionSets.value(24).front().eventFlags & 2u) &&
                  s.movie->buttonActionSets.value(24).front().keyCode == 65 &&
                  s.movie->buttonActionSets.value(24).front().conditionFlags != 0,
              "DefineButton2 key condition mask or key code was not decoded");
        s.resume();
        s.enqueueInput({"key:65", 0, 0, true});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 4,
              "DefineButton2 key press did not select the down visual state");
        s.enqueueInput({"key:A", 0, 0, true});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 4,
              "DefineButton2 named key press did not select the down visual state");
        s.enqueueInput({"key:65", 0, 0, false});
        s.advance(0.0);
        check(s.movie->buttonVisualState(24) == 1,
              "DefineButton2 key release did not restore the up visual state");
        s.open(dir + "/button2-rollover-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(25).isEmpty() &&
                  (s.movie->buttonActionSets.value(25).front().eventFlags & 16u),
              "DefineButton2 rollover condition mask was not decoded");
        s.open(dir + "/button2-rollout-condition-demo.swf");
        check(!s.movie->buttonActionSets.value(26).isEmpty() &&
                  (s.movie->buttonActionSets.value(26).front().eventFlags & 32u),
              "DefineButton2 rollout condition mask was not decoded");
        s.open(dir + "/button2-ordered-conditions-demo.swf");
        check(s.movie->buttonActionSets.value(27).size() == 2 &&
                  s.movie->buttonActionSets.value(27)[0].records.front().opcode == 6 &&
                  s.movie->buttonActionSets.value(27)[1].records.front().opcode == 7,
              "DefineButton2 condition record ordering was not preserved");
        s.open(dir + "/button2-state-actions-demo.swf");
        s.resolution = {650, 550};
        check(s.movie->buttonActionSets.value(99).size() == 2 &&
                  (s.movie->buttonActionSets.value(99)[0].eventFlags & 8u) &&
                  (s.movie->buttonActionSets.value(99)[1].eventFlags & 128u) &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 99,
              "DefineButton2 state-specific action fixture was not decoded");
        s.resume();
        s.enqueueInput({"mouse", 110, 110, true});
        s.advance(0.0);
        check(s.tick == 1, "DefineButton2 press action did not advance the timeline");
        s.enqueueInput({"mouse", 10, 10, false});
        s.advance(0.0);
        check(s.tick == 0, "DefineButton2 release action did not reverse the timeline");
        s.open(dir + "/button2-hover-actions-demo.swf");
        s.resolution = {650, 550};
        check(s.movie->buttonActionSets.value(100).size() == 2 &&
                  (s.movie->buttonActionSets.value(100)[0].eventFlags & 16u) &&
                  (s.movie->buttonActionSets.value(100)[1].eventFlags & 32u) &&
                  s.movie->buttonActionSets.value(100)[0].records.size() == 1 &&
                  s.movie->buttonActionSets.value(100)[0].records.front().opcode == 4 &&
                  s.movie->buttonActionSets.value(100)[1].records.size() == 1 &&
                  s.movie->buttonActionSets.value(100)[1].records.front().opcode == 5 &&
                  s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 100,
              "DefineButton2 rollover/rollout actions were not decoded");
        s.resume();
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        check(s.pointerButtonTarget == 0,
              "DefineButton2 outside move unexpectedly selected a target");
        check(s.movie->buttonAtPoint(0, {110, 110}, {650, 550}) == 100,
              "DefineButton2 rollover hit target changed after an outside move");
        s.enqueueInput({"mousemove", 110, 110, false});
        s.advance(0.0);
        check(s.pointerButtonTarget == 100,
              "DefineButton2 rollover did not retain the entered target");
        check(s.tick == 1, "DefineButton2 rollover action did not advance the timeline");
        s.enqueueInput({"mousemove", 10, 10, false});
        s.advance(0.0);
        check(s.tick == 0, "DefineButton2 rollout action did not reverse the timeline");
        bool badBitmap = false;
        try {
            s.open(dir + "/bad-bitmap-demo.swf");
        } catch (...) {
            badBitmap = true;
        }
        check(badBitmap, "Malformed bitmap demo was accepted");
        bool badJpeg = false;
        try {
            s.open(dir + "/bad-jpeg-demo.swf");
        } catch (...) {
            badJpeg = true;
        }
        check(badJpeg, "Malformed JPEG demo was accepted");
        s.open(dir + "/asset-placeholder-demo.swf");
        check(!s.playable && s.paused && s.movie->warnings.join(" ").contains("Tag 48"),
              "Unsupported font/video asset tags were not diagnosed safely");
        bool deepNesting = false;
        try {
            s.open(dir + "/deep-nesting-demo.swf");
        } catch (...) {
            deepNesting = true;
        }
        check(deepNesting, "Deep nesting demo exceeded parser limits without rejection");
        s.open(dir + "/nested-depth-demo.swf");
        check(s.playable && !s.movie->sprites.isEmpty(), "Nested-depth demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235),
              "Supported nested sprites did not render through all levels");
        s.open(dir + "/replace-depth-demo.swf");
        check(s.playable && s.movie->swf.frames == 2, "Replace-depth demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(110, 110) == QColor(55, 201, 235) &&
                  s.movie->render(1, {650, 550}).pixelColor(110, 110) == QColor(235, 90, 55),
              "Replace-depth demo did not replace the display character");
        s.open(dir + "/invalid-remove-demo.swf");
        check(s.playable && !s.movie->render(0, {650, 550}).isNull(),
              "Empty remove-depth demo was not handled safely");
        s.open(dir + "/frame-count-mismatch-demo.swf");
        check(!s.playable && s.paused &&
                  s.movie->warnings.join(" ").contains("Root frame count differs"),
              "Frame-count mismatch demo was accepted");
        s.open(dir + "/background-change-demo.swf");
        check(s.playable && s.movie->swf.frames == 2,
              "Background-change demo was not playable");
        check(s.movie->render(0, {650, 550}).pixelColor(10, 10) == QColor(24, 34, 52) &&
                  s.movie->render(1, {650, 550}).pixelColor(10, 10) == QColor(90, 40, 120),
              "Background-change demo did not update the rendered background");
        s.open(dir + "/frame-label-demo.swf");
        check(s.playable && s.movie->frameLabels.value(0) == "intro" &&
                  s.movie->frameLabels.value(1) == "play",
              "Frame-label demo labels were not parsed");
        check(s.movie->frameForLabel("intro") == 0 && s.movie->frameForLabel("play") == 1 &&
                  !s.movie->frameForLabel("missing"),
              "Frame-label lookup behavior was incorrect");
        check(!s.movie->frameAnchors.contains(0) && s.movie->frameAnchors.contains(1),
              "Frame-label anchor flag was not preserved");
        check(s.gotoLabel("play") && s.tick == 1 && s.paused,
              "Session labeled stop navigation failed");
        check(s.gotoLabel("intro", true) && s.tick == 0 && !s.paused,
              "Session labeled play navigation failed");
        check(!s.gotoLabel("missing"), "Unknown frame label was accepted");
        s.open(dir + "/label-edge-demo.swf");
        check(s.playable && s.movie->frameLabels.value(1) == "ümlaut" &&
                  s.movie->frameForLabel("same") == 0 && s.movie->frameForLabel("ümlaut") == 1,
              "Duplicate or UTF-8 frame labels were not resolved deterministically");
        s.pause();
        s.save(tmp.path() + "/label-state.nsstate");
        nsr::Session labelRestored;
        labelRestored.restore(tmp.path() + "/label-state.nsstate");
        check(labelRestored.tick == 0 && labelRestored.paused,
              "Paused labeled-navigation state was not restored");
        bool badLabel = false;
        try {
            s.open(dir + "/bad-frame-label-demo.swf");
        } catch (...) {
            badLabel = true;
        }
        check(badLabel, "Malformed frame-label demo was accepted");
        s.open(dir + "/sprite-label-demo.swf");
        check(s.playable && s.movie->sprites.contains(50) &&
                  s.movie->sprites[50].labels.value(0) == "child-start" &&
                  s.movie->sprites[50].labels.value(1) == "child-end" &&
                  s.movie->sprites[50].anchors.contains(1),
              "Nested sprite frame labels were not preserved");
        check(s.movie->sprites[50].frameForLabel("child-start") == 0 &&
                  s.movie->sprites[50].frameForLabel("child-end") == 1 &&
                  !s.movie->sprites[50].frameForLabel("missing"),
              "Nested sprite frame-label lookup was incorrect");
        s.open(dir + "/sprite-background-demo.swf");
        check(s.playable && s.movie->sprites.contains(52) &&
                  s.movie->sprites[52].backgroundFrames.value(0) == QColor(18, 36, 54),
              "Nested sprite background change was not preserved");
        bool badSpriteLabel = false;
        try {
            s.open(dir + "/bad-sprite-label-demo.swf");
        } catch (...) {
            badSpriteLabel = true;
        }
        check(badSpriteLabel, "Malformed nested sprite frame label was accepted");
        s.open(dir + "/large-bad-sprite-label-demo.swf");
        check(s.playable && s.movie && s.movie->timeline.frames.size() >= 1,
              "Large malformed nested sprite label did not enter bounded recovery");
        s.open(dir + "/medium-bad-sprite-label-demo.swf");
        check(s.playable && s.movie && s.movie->timeline.frames.size() >= 1,
              "Medium malformed nested sprite label did not enter bounded recovery");
        bool badSymbolClass = false;
        try {
            s.open(dir + "/bad-symbolclass-demo.swf");
        } catch (...) {
            badSymbolClass = true;
        }
        check(badSymbolClass, "Malformed SymbolClass demo was accepted");
        auto doc = QJsonDocument::fromJson(data);
        auto object = doc.object();
        object["sha256"] = "wrong";
        QFile corrupt(tmp.path() + "/bad.nsstate");
        check(corrupt.open(QIODevice::WriteOnly), "Cannot write corrupt test");
        corrupt.write(QJsonDocument(object).toJson());
        corrupt.close();
        bool rejected = false;
        try {
            restored.restore(corrupt.fileName());
        } catch (...) {
            rejected = true;
        }
        check(rejected && restored.tick == nativeRestoredTick,
              "Invalid state was accepted or damaged current session");
        for (auto name : {"missing-character.swf", "cyclic-sprite.swf"}) {
            s.open(dir + "/" + name);
            check(!s.playable, "Invalid character graph accepted");
            check(!s.movie->render(0, {650, 550}).isNull(), "Diagnostic render failed");
        }
        bool duplicate = false;
        try {
            s.open(dir + "/duplicate-character.swf");
        } catch (...) {
            duplicate = true;
        }
        check(duplicate, "Duplicate character accepted");
        s.open(dir + "/unsupported.swf");
        check(!s.playable && s.paused && s.capabilityState() == "unsupported",
              "Unsupported tag capability was not reported");
        s.open(dir + "/opaque-tag-demo.swf");
        check(s.playable && s.movie->opaqueTags.value(253).size() == 1 &&
                  !s.movie->warnings.contains("Tag 25 is not implemented") &&
                  !s.movie->warnings.contains("Tag 93 is not implemented") &&
                  !s.movie->assets.empty() && s.movie->assets.back().kind == "OpaqueTag",
              "Bounded producer metadata tag was not retained safely");
        s.open(dir + "/opaque-high-tag-demo.swf");
        check(s.playable && s.movie->opaqueTags.value(1002).size() == 1,
              "Bounded high producer metadata tag was not retained safely");
        s.open(dir + "/unsupported.swf");
        s.save(state);
        auto timelineState = QJsonDocument::fromJson(bytes(state)).object();
        check(timelineState["runtimeState"] == "timeline" &&
                  timelineState["pauseReason"] == "unsupported",
              "Paused unsupported movie did not save a timeline state");
        nsr::Session timelineRestored;
        timelineRestored.restore(state);
        check(!timelineRestored.playable && timelineRestored.paused,
              "Timeline state did not restore for an unsupported movie");
        {
            const QDir fixtureDir(dir);
            const auto fixtureFiles = fixtureDir.entryList({"*.swf"}, QDir::Files, QDir::Name);
            check(fixtureFiles.contains("avm1-demo.swf") && fixtureFiles.contains("avm2-demo.swf") &&
                      fixtureFiles.contains("text-placeholder-demo.swf") &&
                      fixtureFiles.contains("interactive-placeholder-demo.swf") &&
                      fixtureFiles.contains("bad-abc-demo.swf") && fixtureFiles.size() >= 60,
                  "Generated compatibility corpus is incomplete");
            for (const auto &fixture : fixtureFiles) {
                const auto path = fixtureDir.filePath(fixture);
                bool rejectedFixture = false;
                try {
                    s.open(path);
                    if (s.movie)
                        check(!s.movie->render(0, {320, 240}).isNull(), "Fixture smoke render failed");
                } catch (const std::exception &) {
                    rejectedFixture = true;
                }
                const auto expectedRejected = fixture == "bad-bitmap-demo.swf" ||
                                              fixture == "bad-jpeg-demo.swf" ||
                                              fixture == "bad-placement-demo.swf" ||
                                              fixture == "bad-sound-demo.swf" ||
                                              fixture == "bad-frame-label-demo.swf" ||
                                              fixture == "bad-sprite-label-demo.swf" ||
                                              fixture == "bad-symbolclass-demo.swf" ||
                                              fixture == "deep-nesting-demo.swf" ||
                                              fixture.startsWith("truncated") ||
                                              fixture == "oversize.swf" ||
                                              fixture == "resource-limit-demo.swf" ||
                                              fixture == "duplicate-character.swf";
                check(rejectedFixture == expectedRejected,
                      ("Unexpected fixture result: " + fixture).toStdString().c_str());
            }
        }
        s.close();
        check(!s.compiler && !s.movie, "Close did not discard native code and assets");
        std::cout
            << "PASS: ABC parsing, native execution, invalid bytecode, shapes, sprites, speed, "
               "pause, resolution, state restore/recompile, hash rejection, unsupported playback\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
