#include "avm1_schema.h"
#include "logger.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QVariant>
#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>

namespace nsr {
namespace {

QString profilePath(uint8_t version) {
    const auto override = qEnvironmentVariable("NSR_AVM1_SCHEMA_DIR");
    const auto directory = override.isEmpty()
                               ? QDir(QCoreApplication::applicationDirPath())
                                     .filePath(QStringLiteral("schemas/avm1"))
                               : override;
    return QDir(directory).filePath(QStringLiteral("swf%1.json").arg(version));
}

QString jsonValueText(const QJsonValue &value) {
    if (value.isString())
        return value.toString();
    if (value.isArray())
        return QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact));
    if (value.isObject())
        return QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    if (value.isBool())
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    if (value.isDouble())
        return QString::number(value.toDouble(), 'g', 16);
    return {};
}

Avm1RecordLayout recordLayout(const QString &name) {
    if (name == QStringLiteral("standard"))
        return Avm1RecordLayout::Standard;
    if (name == QStringLiteral("define-function"))
        return Avm1RecordLayout::DefineFunction;
    if (name == QStringLiteral("define-function2"))
        return Avm1RecordLayout::DefineFunction2;
    if (name == QStringLiteral("with"))
        return Avm1RecordLayout::With;
    if (name == QStringLiteral("try"))
        return Avm1RecordLayout::Try;
    throw std::runtime_error("Unknown AVM1 record layout in schema: " + name.toStdString());
}

Avm1ActionDisposition disposition(const QString &name) {
    if (name == QStringLiteral("dispatch_runtime_action") ||
        name == QStringLiteral("terminates_during_action_decoding"))
        return Avm1ActionDisposition::Implemented;
    if (name == QStringLiteral("ignore_and_continue") ||
        name == QStringLiteral("validate_then_ignore"))
        return Avm1ActionDisposition::IgnoreAndContinue;
    if (name == QStringLiteral("stop_action_block_unsupported") ||
        name == QStringLiteral("stop_action_block_unknown_semantics"))
        return Avm1ActionDisposition::StopActionBlock;
    throw std::runtime_error("Unknown AVM1 runtime disposition in schema: " + name.toStdString());
}

void applyProfile(Avm1ActionSchema &resolved, uint8_t version,
                  const QString &expectedParent) {
    QFile file(profilePath(version));
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Cannot open AVM1 schema profile " +
                                 file.fileName().toStdString() + ": " +
                                 file.errorString().toStdString());
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        throw std::runtime_error("Malformed AVM1 schema profile " +
                                 file.fileName().toStdString() + ": " +
                                 parseError.errorString().toStdString());

    const auto root = document.object();
    if (root.value(QStringLiteral("format")).toString() !=
            QStringLiteral("NativeSwfRunner.avm1-schema"))
        throw std::runtime_error("Invalid AVM1 schema format in " + file.fileName().toStdString());
    if (root.value(QStringLiteral("swfVersion")).toInt() != version)
        throw std::runtime_error("AVM1 schema version/file mismatch in " +
                                 file.fileName().toStdString());
    if (root.value(QStringLiteral("schemaVersion")).toInt() != 1)
        throw std::runtime_error("Unsupported AVM1 schema revision in " +
                                 file.fileName().toStdString());
    const auto parentValue = root.value(QStringLiteral("inherits"));
    const auto parent = parentValue.isNull() ? QString() : parentValue.toString();
    if (parent != expectedParent)
        throw std::runtime_error("Invalid AVM1 schema inheritance in " +
                                 file.fileName().toStdString());
    const auto actions = root.value(QStringLiteral("actions"));
    if (!actions.isArray())
        throw std::runtime_error("AVM1 schema actions must be an array in " +
                                 file.fileName().toStdString());

    QSet<int> seen;
    for (const auto &value : actions.toArray()) {
        if (!value.isObject())
            throw std::runtime_error("AVM1 schema action entry must be an object");
        const auto action = value.toObject();
        const auto codeValue = action.value(QStringLiteral("opcode"));
        const auto code = codeValue.toInt(-1);
        const auto name = action.value(QStringLiteral("name")).toString();
        const auto operandSchema = action.value(QStringLiteral("operandSchema"));
        const auto operandShape = action.value(QStringLiteral("operandShape"));
        const auto actionDisposition = action.value(QStringLiteral("disposition")).toString();
        const auto introduced = action.value(QStringLiteral("introducedVersion")).toInt(version);
        if (code < 0 || code > 255 || name.isEmpty() ||
            (!operandSchema.isString() && !operandSchema.isArray()) || actionDisposition.isEmpty() ||
            !operandShape.isObject() || introduced < 1 ||
            introduced > 7 || seen.contains(code))
            throw std::runtime_error("Invalid or duplicate AVM1 action entry in " +
                                     file.fileName().toStdString());
        seen.insert(code);
        auto &definition = resolved.actions[size_t(code)];
        if (version == 1) {
            if (definition.defined)
                throw std::runtime_error("Duplicate base AVM1 action definition");
        } else if (introduced != version ||
                   (definition.defined && definition.introducedVersion != introduced) ||
                   !action.value(QStringLiteral("available")).toBool(false)) {
            throw std::runtime_error("Invalid AVM1 action override in " +
                                     file.fileName().toStdString());
        }
        auto layoutName = action.value(QStringLiteral("recordLayout")).toString();
        if (layoutName.isEmpty())
            layoutName = QStringLiteral("standard");
        definition.name = name;
        definition.provider.clear();
        definition.operandSchema = jsonValueText(operandSchema);
        definition.operandShape = operandShape.toObject();
        definition.recordLayout = recordLayout(layoutName);
        definition.disposition = disposition(actionDisposition);
        definition.introducedVersion = uint8_t(introduced);
        definition.defined = true;
        definition.available = action.value(QStringLiteral("available")).toBool(false);
        if (version == 1 && definition.available != (introduced <= version))
            throw std::runtime_error("Incorrect base-profile action availability in " +
                                     file.fileName().toStdString());
    }

    const auto extensions = root.value(QStringLiteral("providerExtensions"));
    if (!extensions.isUndefined() && !extensions.isArray())
        throw std::runtime_error("AVM1 schema providerExtensions must be an array in " +
                                 file.fileName().toStdString());
    if (!extensions.toArray().isEmpty() && version != 1)
        throw std::runtime_error("Unversioned AVM1 provider extensions must be in swf1.json");
    for (const auto &value : extensions.toArray()) {
        if (!value.isObject())
            throw std::runtime_error("AVM1 provider extension entry must be an object");
        const auto action = value.toObject();
        const auto code = action.value(QStringLiteral("opcode")).toInt(-1);
        const auto name = action.value(QStringLiteral("name")).toString();
        const auto provider = action.value(QStringLiteral("provider")).toString();
        const auto versionStatus =
            action.value(QStringLiteral("minimumVersionStatus")).toString();
        const auto operandSchema = action.value(QStringLiteral("operandSchema"));
        const auto operandShape = action.value(QStringLiteral("operandShape"));
        const auto actionDisposition = action.value(QStringLiteral("disposition")).toString();
        if (code < 0 || code > 255 || name.isEmpty() || provider.isEmpty() ||
            (versionStatus != QStringLiteral("unknown") &&
             versionStatus != QStringLiteral("runner-local")) ||
            action.contains(QStringLiteral("introducedVersion")) ||
            (!operandSchema.isString() && !operandSchema.isArray()) ||
            actionDisposition.isEmpty() || !operandShape.isObject() || seen.contains(code))
            throw std::runtime_error("Invalid or duplicate AVM1 provider extension in " +
                                     file.fileName().toStdString());
        seen.insert(code);
        auto &definition = resolved.actions[size_t(code)];
        if (definition.defined)
            throw std::runtime_error("Duplicate AVM1 provider extension definition");
        auto layoutName = action.value(QStringLiteral("recordLayout")).toString();
        if (layoutName.isEmpty())
            layoutName = QStringLiteral("standard");
        definition.name = name;
        definition.provider = provider;
        definition.operandSchema = jsonValueText(operandSchema);
        definition.operandShape = operandShape.toObject();
        definition.recordLayout = recordLayout(layoutName);
        definition.disposition = disposition(actionDisposition);
        definition.introducedVersion = 0;
        definition.defined = true;
        definition.available = true;
    }
}

} // namespace

bool validateAvm1Operands(const QJsonObject &shape, const QByteArray &payload,
                          uint8_t swfVersion) {
    qsizetype position = 0;
    QHash<QString, quint64> integers;
    const auto conditionMatches = [&integers](const QString &condition) {
        const auto terms = condition.split(QLatin1Char('&'), Qt::SkipEmptyParts);
        if (terms.size() != 2)
            return false;
        bool maskValid = false;
        const auto mask = terms[1].trimmed().toULongLong(&maskValid, 0);
        return maskValid && (integers.value(terms[0].trimmed()) & mask) != 0;
    };
    std::function<bool(const QJsonObject &)> consumeField;
    consumeField = [&](const QJsonObject &field) {
        auto declaredEncoding = field.value(QStringLiteral("encoding")).toString();
        if (declaredEncoding.isEmpty())
            declaredEncoding = field.value(QStringLiteral("type")).toString();
        if (declaredEncoding == QStringLiteral("CSTRING"))
            declaredEncoding = QStringLiteral("cstring");
        else if (declaredEncoding == QStringLiteral("FLOAT32LE"))
            declaredEncoding = QStringLiteral("float32le");
        else if (declaredEncoding == QStringLiteral("SWF_DOUBLE"))
            declaredEncoding = QStringLiteral("swf-double");
        else if (declaredEncoding == QStringLiteral("U8"))
            declaredEncoding = QStringLiteral("u8");
        else if (declaredEncoding == QStringLiteral("U16LE"))
            declaredEncoding = QStringLiteral("u16le");
        else if (declaredEncoding == QStringLiteral("U32LE"))
            declaredEncoding = QStringLiteral("u32le");
        if (declaredEncoding != QStringLiteral("conditional") &&
            field.contains(QStringLiteral("when")) &&
            !conditionMatches(field.value(QStringLiteral("when")).toString()))
            return true;
        auto encoding = declaredEncoding;
        if (encoding == QStringLiteral("conditional")) {
            const auto selected = conditionMatches(field.value(QStringLiteral("when")).toString())
                                      ? field.value(QStringLiteral("then")).toString()
                                      : field.value(QStringLiteral("otherwise")).toString();
            encoding = selected;
        }
        if (encoding == QStringLiteral("repeated")) {
            const auto countName = field.value(QStringLiteral("countFrom")).toString();
            const auto count = integers.value(countName, std::numeric_limits<quint64>::max());
            if (count == std::numeric_limits<quint64>::max() || count > uint64_t(payload.size()))
                return false;
            const auto fields = field.value(QStringLiteral("fields")).toArray();
            const auto item = field.value(QStringLiteral("item")).toObject();
            if (fields.isEmpty() && item.isEmpty())
                return false;
            for (quint64 index = 0; index < count; ++index) {
                if (!fields.isEmpty()) {
                    for (const auto &nested : fields)
                        if (!nested.isObject() || !consumeField(nested.toObject()))
                            return false;
                } else if (!consumeField(item)) {
                    return false;
                }
            }
            return true;
        }
        if (encoding == QStringLiteral("cstring")) {
            const auto end = payload.indexOf('\0', position);
            if (end < position)
                return false;
            position = end + 1;
            return true;
        }
        qsizetype width = 0;
        if (encoding == QStringLiteral("u8") || encoding == QStringLiteral("u8-boolean"))
            width = 1;
        else if (encoding == QStringLiteral("u16le") || encoding == QStringLiteral("s16le"))
            width = 2;
        else if (encoding == QStringLiteral("u32le") || encoding == QStringLiteral("s32le") ||
                 encoding == QStringLiteral("float32le"))
            width = 4;
        else if (encoding == QStringLiteral("swf-double"))
            width = 8;
        else
            return false;
        if (position + width > payload.size())
            return false;
        quint64 value = 0;
        if (encoding == QStringLiteral("u8") || encoding == QStringLiteral("u8-boolean"))
            value = uint8_t(payload[position]);
        else if (encoding == QStringLiteral("u16le"))
            value = uint16_t(uint8_t(payload[position])) |
                     (uint16_t(uint8_t(payload[position + 1])) << 8);
        else if (encoding == QStringLiteral("u32le"))
            value = uint32_t(uint8_t(payload[position])) |
                     (uint32_t(uint8_t(payload[position + 1])) << 8) |
                     (uint32_t(uint8_t(payload[position + 2])) << 16) |
                     (uint32_t(uint8_t(payload[position + 3])) << 24);
        const auto name = field.value(QStringLiteral("name")).toString();
        if (!name.isEmpty())
            integers.insert(name, value);
        position += width;
        return true;
    };
    const auto consumeFields = [&consumeField](const QJsonArray &fields) {
        for (const auto &field : fields)
            if (!field.isObject() || !consumeField(field.toObject()))
                return false;
        return true;
    };

    const auto kind = shape.value(QStringLiteral("kind")).toString();
    if (shape.value(QStringLiteral("repeatUntil")).toString() ==
            QStringLiteral("ActionLength")) {
        const auto entry = shape.value(QStringLiteral("entry")).toObject();
        const auto typeField = entry.value(QStringLiteral("typeField")).toObject();
        if (typeField.value(QStringLiteral("type")).toString() != QStringLiteral("U8"))
            return false;
        const auto variants = entry.value(QStringLiteral("variants")).toObject();
        qsizetype entries = 0;
        while (position < payload.size()) {
            if (++entries > payload.size())
                return false;
            const auto type = uint8_t(payload[position++]);
            const auto variantValue = variants.value(QString::number(type));
            if (!variantValue.isArray()) {
                Logger::global().scoped("avm1.schema").debug(
                    "ActionPush has unknown type byte " + std::to_string(type));
                return false;
            }
            if (!consumeFields(variantValue.toArray()))
                return false;
        }
        return position == payload.size();
    }
    if (kind == QStringLiteral("fixed") || kind == QStringLiteral("conditional"))
        return consumeFields(shape.value(QStringLiteral("fields")).toArray()) &&
               position == payload.size();
    if (kind == QStringLiteral("counted")) {
        const auto countField = shape.value(QStringLiteral("count")).toObject();
        const auto item = shape.value(QStringLiteral("item")).toObject();
        if (!consumeField(countField))
            return false;
        const auto countName = countField.value(QStringLiteral("name")).toString();
        const auto count = integers.value(countName, std::numeric_limits<quint64>::max());
        if (count == std::numeric_limits<quint64>::max() || count > uint64_t(payload.size()))
            return false;
        for (quint64 index = 0; index < count; ++index)
            if (!consumeField(item))
                return false;
        return position == payload.size();
    }
    if (kind == QStringLiteral("tagged-sequence")) {
        const auto variants = shape.value(QStringLiteral("variants")).toArray();
        const auto tagEncoding = shape.value(QStringLiteral("tagEncoding")).toString();
        const auto tagWidth = tagEncoding == QStringLiteral("u8") ? 1 : 0;
        if (!tagWidth)
            return false;
        while (position < payload.size()) {
            const auto tag = uint8_t(payload[position++]);
            const auto variant = std::find_if(variants.cbegin(), variants.cend(),
                                               [tag](const QJsonValue &value) {
                                                   return value.toObject()
                                                              .value(QStringLiteral("tag"))
                                                              .toInt(-1) == tag;
                                               });
            if (variant == variants.cend())
                return false;
            const auto entry = variant->toObject();
            if (swfVersion && entry.value(QStringLiteral("introducedVersion")).toInt(1) >
                                  swfVersion)
                return false;
            if (!consumeFields(entry.value(QStringLiteral("fields")).toArray()))
                return false;
        }
        return position == payload.size();
    }
    if (kind == QStringLiteral("extended-body")) {
        if (!consumeFields(shape.value(QStringLiteral("metadataFields")).toArray()))
            return false;
        quint64 bodySize = 0;
        const auto body = shape.value(QStringLiteral("body")).toObject();
        const auto lengthFrom = body.value(QStringLiteral("lengthFrom")).toString();
        if (!lengthFrom.isEmpty()) {
            bodySize = integers.value(lengthFrom, std::numeric_limits<quint64>::max());
            if (bodySize == std::numeric_limits<quint64>::max())
                return false;
        } else {
            for (const auto &nameValue : body.value(QStringLiteral("lengthFields")).toArray()) {
                const auto name = nameValue.toString();
                const auto value = integers.value(name, std::numeric_limits<quint64>::max());
                if (value == std::numeric_limits<quint64>::max() ||
                    bodySize > std::numeric_limits<quint64>::max() - value)
                    return false;
                bodySize += value;
            }
        }
        return bodySize == uint64_t(payload.size() - position);
    }
    return false;
}

std::shared_ptr<const Avm1ActionSchema> Avm1ActionSchema::forSwfVersion(uint8_t swfVersion) {
    static QMutex mutex;
    static std::array<std::shared_ptr<const Avm1ActionSchema>, 256> profiles;
    if (swfVersion > 7)
        throw std::runtime_error("AVM1 JSON profiles currently cover SWF versions 1 through 7");
    const auto requestedVersion = swfVersion ? swfVersion : uint8_t(3);
    const auto maxProfileVersion = requestedVersion;
    QMutexLocker lock(&mutex);
    if (profiles[requestedVersion])
        return profiles[requestedVersion];

    auto resolved = std::make_shared<Avm1ActionSchema>();
    QString parent;
    for (uint8_t version = 1; version <= maxProfileVersion; ++version) {
        applyProfile(*resolved, version, parent);
        parent = QStringLiteral("swf%1.json").arg(version);
    }
    resolved->swfVersion = requestedVersion;
    profiles[requestedVersion] = resolved;
    return resolved;
}

} // namespace nsr
