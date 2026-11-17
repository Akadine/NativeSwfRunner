#pragma once

#include <QJsonObject>
#include <QByteArray>
#include <QString>
#include <array>
#include <cstdint>
#include <memory>

namespace nsr {

/** AVM1 action record layouts that extend the ordinary ActionLength envelope. */
enum class Avm1RecordLayout : uint8_t {
    Standard,
    DefineFunction,
    DefineFunction2,
    With,
    Try,
};

/** Runtime behavior recorded for a known action in the resolved profile. */
enum class Avm1ActionDisposition : uint8_t {
    Unknown,
    Implemented,
    IgnoreAndContinue,
    StopActionBlock,
};

struct Avm1ActionDefinition {
    QString name;
    QString provider;
    QString operandSchema;
    QJsonObject operandShape;
    Avm1RecordLayout recordLayout = Avm1RecordLayout::Standard;
    Avm1ActionDisposition disposition = Avm1ActionDisposition::Unknown;
    /** Zero for a provider/local action with no verified minimum SWF version. */
    uint8_t introducedVersion = 0;
    bool defined = false;
    bool available = false;
};

/** Immutable dense AVM1 metadata table resolved from inherited JSON profiles. */
struct Avm1ActionSchema {
    uint8_t swfVersion = 1;
    std::array<Avm1ActionDefinition, 256> actions;

    /** Resolve and cache the schema chain through the requested SWF version. */
    static std::shared_ptr<const Avm1ActionSchema> forSwfVersion(uint8_t swfVersion);
};

/** Check the bounded operand payload against its already-resolved JSON shape. */
bool validateAvm1Operands(const QJsonObject &shape, const QByteArray &payload,
                          uint8_t swfVersion = 0);

} // namespace nsr
