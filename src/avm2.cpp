#include "avm2.h"
#include "asset_resolver.h"
#include "avm1_vm_ops.h"
#include "audio.h"
#include "logger.h"
#include "movie.h"
#include "reader.h"
#include "vm_instruction.h"

#include <QJsonArray>
#include <QDateTime>
#include <cstring>
#include <QJsonDocument>
#include <QJsonValue>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QFile>
#include <QDir>
#include <QSaveFile>
#include <QUrl>
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace nsr {

static SoundEvent makeSoundEvent(const QString &action, uint16_t assetId,
                                 double position, double volume, double pan) {
    SoundEvent event;
    event.action = action;
    event.assetId = assetId;
    event.position = position;
    event.volume = volume;
    event.pan = pan;
    return event;
}

// Native compatibility methods are exposed through the numeric AvmFunction
// ABI, while AVM2 call sites may carry objects and callbacks. Keep the full
// argument vector available during the call so those methods can preserve
// object identity without changing the portable public value types.
static thread_local const std::vector<AvmValue> *activeAvmCallArguments = nullptr;

/** Convert a number to the unsigned 32-bit value specified by AVM2's ToUint32. */
static uint32_t avmToUint32(double number) {
    if (!std::isfinite(number) || number == 0.)
        return 0;
    // Keep the common signed/unsigned ranges on a direct conversion path;
    // convert only out-of-range inputs through modulo arithmetic.
    if (number >= -2147483648. && number < 4294967296.) {
        if (number < 0.)
            return uint32_t(int32_t(number));
        return uint32_t(number);
    }
    const auto integer = std::trunc(number);
    auto wrapped = std::fmod(integer, 4294967296.);
    if (wrapped < 0.)
        wrapped += 4294967296.;
    return uint32_t(wrapped);
}

/** Convert an AVM value using its AVM2 Number conversion and ToUint32. */
static uint32_t avmToUint32(const AvmValue &value) {
    return avmToUint32(avmNumber(value));
}

/** Convert an AVM2 number to its signed two's-complement ToInt32 value. */
static int32_t avmToInt32(double number) {
    const auto bits = avmToUint32(number);
    const auto signedValue = bits < 0x80000000u
                                 ? int64_t(bits)
                                 : int64_t(bits) - int64_t(0x100000000ull);
    return int32_t(signedValue);
}

/** Convert an AVM value using its AVM2 Number conversion and ToInt32. */
static int32_t avmToInt32(const AvmValue &value) {
    return avmToInt32(avmNumber(value));
}

/** Convert the two's-complement result bits of an AVM2 int opcode to a number. */
static double avmInt32Result(uint32_t bits) {
    const auto value = bits < 0x80000000u
                           ? int64_t(bits)
                           : int64_t(bits) - int64_t(0x100000000ull);
    return double(value);
}

class AvmThrown final : public std::runtime_error {
  public:
    explicit AvmThrown(AvmValue value)
        : std::runtime_error("AVM2 thrown value"), value(std::move(value)) {}
    AvmValue value;
};

static QString avmPropertyName(const QString &raw) {
    const auto separator = raw.lastIndexOf("::");
    return separator >= 0 ? raw.mid(separator + 2) : raw;
}

/**
 * Return whether an AVM2 property name belongs in the opt-in provider trace.
 * Normalize only a real namespace separator so obfuscated leading characters survive.
 */
static bool isProviderTraceName(const QString &raw) {
    static const QStringList names{
        "_-FV", "_-Ef", "_-fX", "_-Et", "_-8d", "_-N", "_-bU", "_-cD",
        "Start", "load", "loadBytes", "getDefinition", "registerClass"};
    return names.contains(avmPropertyName(raw));
}

static QString dictionaryKey(const AvmValue &value) {
    if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object)
        return QString("object:") + QString::number(quintptr(object->get()), 16);
    if (const auto string = std::get_if<QString>(&value))
        return QString("string:") + *string;
    if (const auto number = std::get_if<double>(&value))
        return QString("number:") + QString::number(*number, 'g', 17);
    if (const auto boolean = std::get_if<bool>(&value))
        return QString("bool:") + (*boolean ? "1" : "0");
    if (std::holds_alternative<std::nullptr_t>(value))
        return "null";
    return "undefined";
}

static AvmValue jsonToAvm(const QJsonValue &value) {
    if (value.isNull()) return std::nullptr_t{};
    if (value.isBool()) return value.toBool();
    if (value.isDouble()) return value.toDouble();
    if (value.isString()) return value.toString();
    auto object = std::make_shared<AvmObject>();
    if (value.isArray()) {
        const auto array = value.toArray();
        object->set("length", double(array.size()));
        for (int i = 0; i < array.size(); ++i)
            object->set(QString::number(i), jsonToAvm(array[i]));
    } else if (value.isObject()) {
        const auto jsonObject = value.toObject();
        for (auto it = jsonObject.begin(); it != jsonObject.end(); ++it)
            object->set(it.key(), jsonToAvm(it.value()));
    }
    return object;
}

static QJsonValue avmToJson(const AvmValue &value) {
    if (const auto number = std::get_if<double>(&value)) return *number;
    if (const auto boolean = std::get_if<bool>(&value)) return *boolean;
    if (const auto string = std::get_if<QString>(&value)) return *string;
    if (std::holds_alternative<std::nullptr_t>(value) || std::holds_alternative<std::monostate>(value))
        return QJsonValue::Null;
    if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object) {
        if ((*object)->contains("length")) {
            QJsonArray array;
            const auto length = int(std::max(0., avmNumber((*object)->get("length"))));
            for (int i = 0; i < length; ++i) array.append(avmToJson((*object)->get(QString::number(i))));
            return array;
        }
        QJsonObject result;
        const auto snapshot = (*object)->snapshot().value("properties").toObject();
        for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
            if (it->isObject() && it->toObject().contains("object")) {
                const auto nested = it->toObject().value("object").toObject();
                QJsonObject nestedValues;
                const auto nestedProperties = nested.value("properties").toObject();
                for (auto nestedIt = nestedProperties.begin();
                     nestedIt != nestedProperties.end(); ++nestedIt)
                    nestedValues.insert(nestedIt.key(), *nestedIt);
                result.insert(it.key(), nestedValues);
            } else {
                result.insert(it.key(), *it);
            }
        }
        return result;
    }
    return QJsonValue::Null;
}

AvmValue avmJsonParse(const QString &text) {
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(text.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError)
        return std::monostate{};
    if (document.isArray())
        return jsonToAvm(document.array());
    if (document.isObject())
        return jsonToAvm(document.object());
    return std::monostate{};
}

QString avmJsonStringify(const AvmValue &value) {
    const auto json = avmToJson(value);
    if (json.isObject())
        return QString::fromUtf8(QJsonDocument(json.toObject()).toJson(QJsonDocument::Compact));
    if (json.isArray())
        return QString::fromUtf8(QJsonDocument(json.toArray()).toJson(QJsonDocument::Compact));
    const auto wrapped = QJsonDocument(QJsonArray{json}).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(wrapped).mid(1, wrapped.size() - 2);
}

AvmObjectPtr AvmCallable::avm1Properties() {
    if (!functionProperties) {
        functionProperties = std::make_shared<AvmObject>();
        functionProperties->set("prototype", std::make_shared<AvmObject>());
    }
    return functionProperties;
}

AvmValue AvmObject::get(const QString &name) const {
    auto it = properties.find(name);
    return it == properties.end() ? AvmValue(std::monostate{}) : it.value();
}

void AvmObject::set(const QString &name, AvmValue value) {
    auto existing = properties.find(name);
    if (existing != properties.end() && name != QStringLiteral("text") &&
        name != QStringLiteral("htmlText") && existing.value().index() == value.index()) {
        const auto &current = existing.value();
        bool unchanged = false;
        if (std::holds_alternative<std::monostate>(current)) {
            unchanged = true;
        } else if (const auto oldValue = std::get_if<std::nullptr_t>(&current)) {
            unchanged = std::get<std::nullptr_t>(value) == *oldValue;
        } else if (const auto oldValue = std::get_if<double>(&current)) {
            unchanged = std::bit_cast<uint64_t>(*oldValue) ==
                        std::bit_cast<uint64_t>(std::get<double>(value));
        } else if (const auto oldValue = std::get_if<bool>(&current)) {
            unchanged = *oldValue == std::get<bool>(value);
        } else if (const auto oldValue = std::get_if<QString>(&current)) {
            const auto &newValue = std::get<QString>(value);
            unchanged = oldValue->isNull() == newValue.isNull() && *oldValue == newValue;
        } else if (const auto oldValue = std::get_if<AvmObjectPtr>(&current)) {
            unchanged = *oldValue == std::get<AvmObjectPtr>(value);
        } else if (const auto oldValue = std::get_if<AvmCallablePtr>(&current)) {
            unchanged = *oldValue == std::get<AvmCallablePtr>(value);
        }
        if (unchanged)
            return;
    }
    if (existing == properties.end())
        properties.insert(name, std::move(value));
    else
        existing.value() = std::move(value);
    if (name == QStringLiteral("name") || name == QStringLiteral("depth") ||
        name == QStringLiteral("__timelineInstanceHandle") ||
        name == QStringLiteral("__timelinePlaced"))
        if (const auto owner = parent.lock())
            owner->invalidateTargetChildLookup();
    if ((name == "text" || name == "htmlText") && properties.contains("textWidth")) {
        auto text = avmString(properties.value(name));
        if (name == "htmlText")
            text.remove(QRegularExpression("<[^>]*>"));
        if (properties.contains("maxChars")) {
            const auto maxChars = int(avmNumber(properties.value("maxChars")));
            if (maxChars > 0)
                text.truncate(maxChars);
        }
        if (properties.contains("restrict") &&
            !std::holds_alternative<std::monostate>(properties.value("restrict"))) {
            const auto restrict = avmString(properties.value("restrict"));
            if (!restrict.isEmpty()) {
                QString filtered;
                for (const auto ch : text)
                    if (restrict.contains(ch))
                        filtered += ch;
                text = std::move(filtered);
            }
        }
        if (avmTruthy(properties.value("displayAsPassword")))
            properties.insert("displayText", QString(text.size(), QChar('*')));
        else
            properties.insert("displayText", text);
        properties.insert("text", text);
        properties.insert("htmlText", text);
        properties.insert("textWidth", double(text.size() * 8));
        properties.insert("textHeight", double(text.count('\n') + 1) * 16.);
    }
}

bool AvmObject::contains(const QString &name) const {
    return properties.contains(name);
}

QStringList AvmObject::propertyNames() const {
    return properties.keys();
}

void AvmObject::remove(const QString &name) {
    const bool internalDisplayName =
        name == QStringLiteral("name") &&
        properties.contains(QStringLiteral("__timelineInstanceName"));
    if (!internalDisplayName &&
        (name == QStringLiteral("name") || name == QStringLiteral("depth") ||
         name == QStringLiteral("__timelineInstanceHandle") ||
         name == QStringLiteral("__timelinePlaced")))
        if (const auto owner = parent.lock())
            owner->invalidateTargetChildLookup();
    if (!internalDisplayName)
        properties.remove(name);
    avm1PropertyFlags.remove(name);
    avm1VariableOverrides.remove(name);
}

void AvmObject::clear() {
    if (properties.contains(QStringLiteral("name")) ||
        properties.contains(QStringLiteral("depth")) ||
        properties.contains(QStringLiteral("__timelineInstanceHandle")) ||
        properties.contains(QStringLiteral("__timelinePlaced")))
        if (const auto owner = parent.lock())
            owner->invalidateTargetChildLookup();
    properties.clear();
    avm1PropertyFlags.clear();
    avm1VariableOverrides.clear();
    dictionaryProperties.clear();
}

bool AvmObject::hasAvm1Property(const QString &name) const {
    if (name == QStringLiteral("name") &&
        properties.contains(QStringLiteral("__timelineInstanceName")))
        return avm1VariableOverrides.contains(name);
    return properties.contains(name);
}

AvmValue AvmObject::getAvm1Property(const QString &name) const {
    if (name == QStringLiteral("name") &&
        properties.contains(QStringLiteral("__timelineInstanceName")))
        return avm1VariableOverrides.value(name, AvmValue(std::monostate{}));
    return get(name);
}

void AvmObject::changeAvm1PropertyFlags(const QString &name, uint16_t setFlags, uint16_t clearFlags) {
    if (!hasAvm1Property(name))
        return;
    const auto flags = uint16_t((avm1PropertyFlags.value(name) & ~clearFlags) | setFlags);
    if (flags)
        avm1PropertyFlags.insert(name, flags);
    else
        avm1PropertyFlags.remove(name);
}

bool AvmObject::avm1PropertyVisible(const QString &name, uint8_t version) const {
    if (!hasAvm1Property(name))
        return false;
    // Flash's availability bits are historical and not a simple minimum
    // version field. For example bit 8 is ignored by SWF 5 but hides in 6.
    const uint16_t mask = version < 5 ? 0x7ff8 : version == 5 ? 0x7480
                        : version == 6 ? 0x7500 : version == 7 ? 0x7000
                        : version == 8 ? 0x6000 : version == 9 ? 0x4000 : 0;
    return (avm1PropertyFlags.value(name) & mask) == 0;
}

bool AvmObject::avm1PropertyEnumerable(const QString &name) const {
    return hasAvm1Property(name) && (avm1PropertyFlags.value(name) & 1u) == 0;
}

bool AvmObject::removeAvm1Property(const QString &name) {
    if (!hasAvm1Property(name) || (avm1PropertyFlags.value(name) & 2u))
        return false;
    if (name == QStringLiteral("name") &&
        properties.contains(QStringLiteral("__timelineInstanceName"))) {
        avm1VariableOverrides.remove(name);
        avm1PropertyFlags.remove(name);
        return true;
    }
    remove(name);
    return true;
}

void AvmObject::setAvm1Property(const QString &name, const AvmValue &value) {
    if (avm1PropertyFlags.value(name) & 4u)
        return;
    if (name == QStringLiteral("name") &&
        properties.contains(QStringLiteral("__timelineInstanceName")))
        avm1VariableOverrides.insert(name, value);
    else
        set(name, value);
    changeAvm1PropertyFlags(name, 0, 0xfff8);
}

void AvmObject::setDictionaryValue(const AvmValue &key, AvmValue value) {
    dictionaryProperties.insert(dictionaryKey(key), std::move(value));
}

AvmValue AvmObject::dictionaryValue(const AvmValue &key) const {
    return dictionaryProperties.value(dictionaryKey(key), AvmValue(std::monostate{}));
}

bool AvmObject::containsDictionaryValue(const AvmValue &key) const {
    return dictionaryProperties.contains(dictionaryKey(key));
}

void AvmObject::removeDictionaryValue(const AvmValue &key) {
    dictionaryProperties.remove(dictionaryKey(key));
}

QJsonObject AvmObject::snapshot() const {
    QSet<const AvmObject *> active;
    // Display graphs can contain hundreds of linked timeline instances and
    // repeated named references. Save states remain reloadable without
    // serializing every transient helper object.
    int budget = 128;
    return snapshot(active, budget);
}

QJsonObject AvmObject::snapshot(QSet<const AvmObject *> &active, int &budget) const {
    QJsonObject result;
    if (budget-- <= 0) {
        result.insert("truncated", true);
        return result;
    }
    if (active.contains(this)) {
        result.insert("cycle", true);
        return result;
    }
    active.insert(this);
    QJsonObject values;
    for (auto it = properties.cbegin(); it != properties.cend(); ++it) {
        const auto &value = it.value();
        if (const auto number = std::get_if<double>(&value))
            values.insert(it.key(), *number);
        else if (const auto boolean = std::get_if<bool>(&value))
            values.insert(it.key(), *boolean);
        else if (const auto string = std::get_if<QString>(&value))
            values.insert(it.key(), *string);
        else if (std::holds_alternative<std::nullptr_t>(value))
            values.insert(it.key(), QJsonValue::Null);
        else if (const auto object = std::get_if<AvmObjectPtr>(&value);
                 object && *object && it.key() != "parent" && it.key() != "stage")
            values.insert(it.key(), QJsonObject{{"object", (*object)->snapshot(active, budget)}});
    }
    result.insert("properties", values);
    if (!avm1PropertyFlags.isEmpty()) {
        QJsonObject flags;
        for (auto it = avm1PropertyFlags.cbegin(); it != avm1PropertyFlags.cend(); ++it)
            flags.insert(it.key(), int(it.value()));
        result.insert("avm1PropertyFlags", flags);
    }
    if (!avm1VariableOverrides.isEmpty()) {
        QJsonObject overrides;
        for (auto it = avm1VariableOverrides.cbegin();
             it != avm1VariableOverrides.cend(); ++it) {
            const auto &value = it.value();
            if (const auto number = std::get_if<double>(&value))
                overrides.insert(it.key(), *number);
            else if (const auto boolean = std::get_if<bool>(&value))
                overrides.insert(it.key(), *boolean);
            else if (const auto string = std::get_if<QString>(&value))
                overrides.insert(it.key(), *string);
            else if (std::holds_alternative<std::nullptr_t>(value))
                overrides.insert(it.key(), QJsonValue::Null);
            else if (std::holds_alternative<std::monostate>(value))
                overrides.insert(it.key(), QJsonObject{{"undefined", true}});
            else if (const auto object = std::get_if<AvmObjectPtr>(&value);
                     object && *object) {
                overrides.insert(
                    it.key(), QJsonObject{{"object", (*object)->snapshot(active, budget)}});
            }
        }
        result.insert("avm1VariableOverrides", overrides);
    }
    QJsonArray childValues;
    for (const auto &child : children)
        if (child)
            childValues.append(child->snapshot(active, budget));
    result.insert("children", childValues);
    active.remove(this);
    return result;
}

QByteArray AvmObject::debugScalarDigest() const {
    QStringList names = properties.keys();
    names.sort();
    QByteArray result;
    result.append("children=").append(QByteArray::number(children.size())).append(';');
    for (const auto &name : names) {
        const auto value = avm1VariableOverrides.contains(name)
                               ? avm1VariableOverrides.value(name) : properties.value(name);
        result.append(name.toUtf8()).append('=');
        if (const auto number = std::get_if<double>(&value))
            result.append(QByteArray::number(*number, 'g', 17));
        else if (const auto boolean = std::get_if<bool>(&value))
            result.append(*boolean ? "true" : "false");
        else if (const auto string = std::get_if<QString>(&value))
            result.append(string->toUtf8());
        result.append(';');
    }
    return result;
}

QJsonObject AvmObject::debugScalarState(int maxProperties) const {
    QJsonObject result;
    QStringList names = properties.keys();
    names.sort();
    for (int i = 0; i < names.size() && i < maxProperties; ++i) {
        const auto name = names[i];
        const auto value = avm1VariableOverrides.contains(name)
                               ? avm1VariableOverrides.value(name) : properties.value(name);
        if (const auto number = std::get_if<double>(&value))
            result.insert(name, *number);
        else if (const auto boolean = std::get_if<bool>(&value))
            result.insert(name, *boolean);
        else if (const auto string = std::get_if<QString>(&value))
            result.insert(name, *string);
    }
    result.insert("_children", int(children.size()));
    const auto listenerNames = eventListenerNames();
    if (!listenerNames.isEmpty())
        result.insert("_listeners", listenerNames.join(','));
    return result;
}

void AvmObject::restoreSnapshot(const QJsonObject &snapshot) {
    const auto values = snapshot.value("properties").toObject();
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it->isBool())
            set(it.key(), it->toBool());
        else if (it->isDouble())
            set(it.key(), it->toDouble());
        else if (it->isString())
            set(it.key(), it->toString());
        else if (it->isNull())
            set(it.key(), nullptr);
        else if (it->isObject() && it->toObject().contains("object")) {
            const auto existing = get(it.key());
            if (const auto existingObject = std::get_if<AvmObjectPtr>(&existing);
                existingObject && *existingObject)
                (*existingObject)->restoreSnapshot(it->toObject().value("object").toObject());
            else {
                auto object = std::make_shared<AvmObject>();
                object->restoreSnapshot(it->toObject().value("object").toObject());
                set(it.key(), std::move(object));
            }
        }
    }
    avm1PropertyFlags.clear();
    const auto flags = snapshot.value("avm1PropertyFlags").toObject();
    for (auto it = flags.constBegin(); it != flags.constEnd(); ++it)
        if (properties.contains(it.key()))
            avm1PropertyFlags.insert(it.key(), uint16_t(it.value().toInt()));
    avm1VariableOverrides.clear();
    const auto overrides = snapshot.value("avm1VariableOverrides").toObject();
    for (auto it = overrides.constBegin(); it != overrides.constEnd(); ++it) {
        if (it->isBool())
            avm1VariableOverrides.insert(it.key(), it->toBool());
        else if (it->isDouble())
            avm1VariableOverrides.insert(it.key(), it->toDouble());
        else if (it->isString())
            avm1VariableOverrides.insert(it.key(), it->toString());
        else if (it->isNull())
            avm1VariableOverrides.insert(it.key(), nullptr);
        else if (it->isObject()) {
            const auto value = it->toObject();
            if (value.value("undefined").toBool())
                avm1VariableOverrides.insert(it.key(), std::monostate{});
            else if (value.contains("object")) {
                auto object = std::make_shared<AvmObject>();
                object->restoreSnapshot(value.value("object").toObject());
                avm1VariableOverrides.insert(it.key(), std::move(object));
            }
        }
    }
    const auto childValues = snapshot.value("children").toArray();
    for (int i = 0; i < childValues.size() && i < children.size(); ++i)
        if (children[i])
            children[i]->restoreSnapshot(childValues[i].toObject());
}

void AvmObject::addEventListener(const QString &event, AvmFunction listener) {
    if (event.isEmpty() || !listener)
        return;
    listeners[event].push_back(std::move(listener));
    Logger::global().scoped("avm2.event").debug("registered " + event.toStdString());
}

void AvmObject::addEventListener(const QString &event, AvmEventFunction listener) {
    if (event.isEmpty() || !listener)
        return;
    eventListeners[event].push_back(std::move(listener));
    Logger::global().scoped("avm2.event").debug("registered " + event.toStdString());
}

void AvmObject::removeEventListener(const QString &event) {
    listeners.remove(event);
}

bool AvmObject::hasEventListener(const QString &event) const {
    return !listeners.value(event).isEmpty();
}

QStringList AvmObject::eventListenerNames() const {
    QStringList names;
    names.reserve(listeners.size() + eventListeners.size());
    for (auto it = listeners.cbegin(); it != listeners.cend(); ++it)
        if (!it.value().isEmpty())
            names.push_back(it.key());
    for (auto it = eventListeners.cbegin(); it != eventListeners.cend(); ++it)
        if (!it.value().isEmpty() && !names.contains(it.key()))
            names.push_back(it.key());
    names.sort();
    return names;
}

void AvmObject::removeChildren() {
    if (!children.isEmpty()) {
        ++childListRevisionValue;
        invalidateTargetChildLookup();
    }
    for (const auto &child : children)
        if (child) {
            child->parent.reset();
            child->set("parent", std::monostate{});
            child->dispatchEvent("removed");
            child->setOnStage(false);
        }
    children.clear();
}

bool AvmObject::onStage() const {
    return avmTruthy(get("__onStage")) || avmTruthy(get("isStage"));
}

void AvmObject::setOnStage(bool staged, const AvmObjectPtr &stage) {
    if (contains("__timelineOwner") && !avmTruthy(get("__timelinePlaced")))
        staged = false;
    auto stageObject = stage;
    if (staged && !stageObject) {
        if (avmTruthy(get("isStage")))
            stageObject = std::const_pointer_cast<AvmObject>(shared_from_this());
        else if (const auto stageValue = get("stage");
                 const auto value = std::get_if<AvmObjectPtr>(&stageValue))
            stageObject = *value;
    }
    const auto wasOnStage = onStage();
    const bool isStageObject = avmTruthy(get("isStage"));
    if (!isStageObject && wasOnStage == staged && contains("__onStage") &&
        !contains("__provisionalStage")) {
        const auto currentStageValue = get("stage");
        const auto currentStage = std::get_if<AvmObjectPtr>(&currentStageValue);
        const bool stageMatches = staged
                                      ? stageObject && currentStage && *currentStage == stageObject
                                      : std::holds_alternative<std::monostate>(currentStageValue);
        // Child insertion/removal and timeline placement changes call setOnStage
        // on the changed child. If this node's own state and stage are unchanged,
        // walking its entire descendant tree again is redundant.
        if (stageMatches)
            return;
    }
    if (isStageObject) {
        set("__onStage", staged);
    } else if (staged && stageObject) {
        set("stage", stageObject);
        set("__onStage", true);
        remove("__provisionalStage");
    } else {
        remove("stage");
        set("__onStage", false);
        remove("__provisionalStage");
        staged = false;
    }
    if (!wasOnStage && staged)
        dispatchEvent("addedToStage");
    else if (wasOnStage && !staged)
        dispatchEvent("removedFromStage");
    for (const auto &child : children) {
        if (!child)
            continue;
        const bool childIsPlaced = !child->contains("__timelineOwner") ||
                                   avmTruthy(child->get("__timelinePlaced"));
        child->setOnStage(staged && childIsPlaced, stageObject);
    }
}

size_t AvmObject::dispatchEvent(const QString &event, const std::vector<double> &arguments,
                                bool capture) {
    thread_local unsigned dispatchDepth = 0;
    if (dispatchDepth >= 256) {
        Logger::global().scoped("avm2.event").warn(
            event.toStdString() + " dispatch depth exceeded bounded limit");
        return 0;
    }
    ++dispatchDepth;
    struct DispatchGuard {
        unsigned &depth;
        ~DispatchGuard() { --depth; }
    } guard{dispatchDepth};
    auto eventObject = std::make_shared<AvmObject>();
    eventObject->set("type", event);
    eventObject->set("target", shared_from_this());
    if (event == "keyDown" || event == "keyUp" ||
        event == "KeyboardEvent.KEY_DOWN" || event == "KeyboardEvent.KEY_UP") {
        eventObject->set("keyCode", arguments.empty() ? 0. : arguments[0]);
        eventObject->set("charCode", arguments.empty() ? 0. : arguments[0]);
        eventObject->set("ctrlKey", arguments.size() > 3 && (int(arguments[3]) & 0x04000000));
        eventObject->set("shiftKey", arguments.size() > 3 && (int(arguments[3]) & 0x02000000));
        eventObject->set("altKey", arguments.size() > 3 && (int(arguments[3]) & 0x08000000));
    }
    eventObject->set("bubbles", true);
    eventObject->set("cancelable", true);
    eventObject->set("defaultPrevented", false);
    eventObject->set("propagationStopped", false);
    eventObject->set("immediatePropagationStopped", false);
    eventObject->set("preventDefault", AvmFunction([eventObject](const std::vector<double> &) {
        eventObject->set("defaultPrevented", true);
        return 0.;
    }));
    eventObject->set("stopPropagation", AvmFunction([eventObject](const std::vector<double> &) {
        eventObject->set("propagationStopped", true);
        return 0.;
    }));
    eventObject->set("stopImmediatePropagation", AvmFunction([eventObject](const std::vector<double> &) {
        eventObject->set("propagationStopped", true);
        eventObject->set("immediatePropagationStopped", true);
        return 0.;
    }));
    if (capture) {
        size_t delivered = 0;
        if (const auto owner = parent.lock())
            delivered += owner->dispatchEvent(event, arguments, true);
        const auto callbacks = listeners.value(event);
        for (const auto &callback : callbacks) {
            try {
                callback(arguments);
                ++delivered;
            } catch (const std::exception &error) {
                Logger::global().scoped("avm2.event").debug(
                    event.toStdString() + " listener rejected: " + error.what());
            }
        }
        const auto eventCallbacks = eventListeners.value(event);
        for (const auto &callback : eventCallbacks) {
            try {
                callback(eventObject);
                ++delivered;
            } catch (const std::exception &error) {
                Logger::global().scoped("avm2.event").debug(
                    event.toStdString() + " event listener rejected: " + error.what());
            }
            if (avmTruthy(eventObject->get("immediatePropagationStopped")))
                break;
        }
        return delivered;
    }
    const auto callbacks = listeners.value(event);
    size_t delivered = 0;
    for (const auto &callback : callbacks) {
        try {
            callback(arguments);
            ++delivered;
        } catch (const std::exception &error) {
            Logger::global()
                .scoped("avm2.event")
                .debug(event.toStdString() + " listener rejected: " + error.what());
        }
    }
    const auto eventCallbacks = eventListeners.value(event);
    for (const auto &callback : eventCallbacks) {
        try {
            callback(eventObject);
            ++delivered;
        } catch (const std::exception &error) {
            Logger::global().scoped("avm2.event").debug(
                event.toStdString() + " event listener rejected: " + error.what());
        }
        if (avmTruthy(eventObject->get("immediatePropagationStopped")))
            break;
    }
    if (avmTruthy(eventObject->get("propagationStopped")))
        return delivered;
    if (const auto owner = parent.lock())
        delivered += owner->dispatchEvent(event, arguments);
    return delivered;
}

AvmObjectPtr AvmObject::addChild(AvmObjectPtr child) {
    if (!child)
        return {};
    child->parent = shared_from_this();
    child->set("parent", shared_from_this());
    children.push_back(child);
    ++childListRevisionValue;
    invalidateTargetChildLookup();
    child->dispatchEvent("added");
    const auto stageValue = get("stage");
    const auto stage = avmTruthy(get("isStage"))
                           ? std::optional<AvmObjectPtr>(shared_from_this())
                           : std::get_if<AvmObjectPtr>(&stageValue)
                                 ? std::optional<AvmObjectPtr>(*std::get_if<AvmObjectPtr>(&stageValue))
                                 : std::optional<AvmObjectPtr>{};
    child->setOnStage(onStage(), stage.value_or(AvmObjectPtr{}));
    if (!onStage() && avmTruthy(get("__provisionalStage")) && stage) {
        child->set("stage", *stage);
        child->set("__provisionalStage", true);
    }
    return child;
}

AvmObjectPtr AvmObject::addChildAt(AvmObjectPtr child, size_t index) {
    if (!child)
        return {};
    child->parent = shared_from_this();
    child->set("parent", shared_from_this());
    children.insert(int(std::min(index, size_t(children.size()))), child);
    ++childListRevisionValue;
    invalidateTargetChildLookup();
    child->dispatchEvent("added");
    const auto stageValue = get("stage");
    const auto stage = avmTruthy(get("isStage"))
                           ? std::optional<AvmObjectPtr>(shared_from_this())
                           : std::get_if<AvmObjectPtr>(&stageValue)
                                 ? std::optional<AvmObjectPtr>(*std::get_if<AvmObjectPtr>(&stageValue))
                                 : std::optional<AvmObjectPtr>{};
    child->setOnStage(onStage(), stage.value_or(AvmObjectPtr{}));
    if (!onStage() && avmTruthy(get("__provisionalStage")) && stage) {
        child->set("stage", *stage);
        child->set("__provisionalStage", true);
    }
    return child;
}

void AvmObject::removeChild(AvmObjectPtr child) {
    const auto before = children.size();
    children.removeAll(child);
    if (children.size() != before) {
        ++childListRevisionValue;
        invalidateTargetChildLookup();
    }
    if (child && child->parent.lock().get() == this)
        child->parent.reset();
    if (child) {
        child->set("parent", std::monostate{});
        child->dispatchEvent("removed");
        child->setOnStage(false);
    }
}

AvmObjectPtr AvmObject::removeChildAt(size_t index) {
    if (index >= size_t(children.size()))
        return {};
    auto child = children[int(index)];
    children.removeAt(int(index));
    ++childListRevisionValue;
    invalidateTargetChildLookup();
    if (child) {
        child->parent.reset();
        child->set("parent", std::monostate{});
        child->dispatchEvent("removed");
        child->setOnStage(false);
    }
    return child;
}

AvmObjectPtr AvmObject::childAt(size_t index) const {
    return index < size_t(children.size()) ? children[int(index)] : AvmObjectPtr{};
}

size_t AvmObject::childIndex(AvmObjectPtr child) const {
    const auto index = children.indexOf(child);
    return index < 0 ? size_t(-1) : size_t(index);
}

void AvmObject::setChildIndex(AvmObjectPtr child, size_t index) {
    const auto current = childIndex(child);
    if (current == size_t(-1) || children.isEmpty())
        return;
    children.removeAt(int(current));
    children.insert(int(std::min(index, size_t(children.size()))), child);
    ++childListRevisionValue;
    invalidateTargetChildLookup();
}

void AvmObject::swapChildren(AvmObjectPtr first, AvmObjectPtr second) {
    const auto a = childIndex(first), b = childIndex(second);
    if (a == size_t(-1) || b == size_t(-1) || a == b)
        return;
    children.swapItemsAt(int(a), int(b));
    ++childListRevisionValue;
    invalidateTargetChildLookup();
}

AvmObjectPtr AvmObject::targetChildByName(const QString &name,
                                          bool caseInsensitive) const {
    if (targetChildLookupCacheRevisionValue != targetChildRevisionValue) {
        targetChildLookupCache.clear();
        targetChildLookupCacheRevisionValue = targetChildRevisionValue;
    }
    const auto key = (caseInsensitive ? QStringLiteral("ci:")
                                      : QStringLiteral("cs:")) +
                     (caseInsensitive ? name.toCaseFolded() : name);
    if (const auto cached = targetChildLookupCache.constFind(key);
        cached != targetChildLookupCache.cend())
        return cached.value();

    AvmObjectPtr matchingChild;
    auto matchingDepth = std::numeric_limits<double>::infinity();
    for (size_t i = 0; i < childCount(); ++i) {
        const auto child = childAt(i);
        if (!child)
            continue;
        const auto liveName = avmString(child->get("name"));
        const auto handleName = avmString(child->get("__timelineInstanceHandle"));
        const bool nameMatches = liveName == name ||
            (liveName.isEmpty() && handleName == name);
        const bool legacyNameMatches = caseInsensitive &&
            (liveName.compare(name, Qt::CaseInsensitive) == 0 ||
             (liveName.isEmpty() &&
              handleName.compare(name, Qt::CaseInsensitive) == 0));
        if (!avmTruthy(child->get("__timelinePlaced")) ||
            (!nameMatches && !legacyNameMatches))
            continue;
        const auto depthValue = avmNumber(child->get("depth"));
        const auto depth = std::isfinite(depthValue) ? depthValue : double(i);
        // AVM1 resolves duplicate names to the lowest-depth live placement.
        if (!matchingChild || depth < matchingDepth) {
            matchingChild = child;
            matchingDepth = depth;
        }
    }
    constexpr qsizetype maxCachedTargetChildNames = 512;
    if (targetChildLookupCache.size() >= maxCachedTargetChildNames)
        targetChildLookupCache.clear();
    targetChildLookupCache.insert(key, matchingChild);
    return matchingChild;
}

AvmValue AvmObject::valueAt(size_t index) const {
    return get(QString::number(index));
}

bool AvmClass::inherits(const QString &name) const {
    for (auto current = this; current; current = current->base.get())
        if (current->info.name == name ||
            std::find(current->info.interfaces.cbegin(), current->info.interfaces.cend(), name) !=
                current->info.interfaces.cend())
            return true;
    return false;
}

const Trait *AvmClass::findTrait(const QString &name) const {
    for (const auto &trait : info.instanceTraits)
        if (trait.name == name)
            return &trait;
    return base ? base->findTrait(name) : nullptr;
}

AvmObjectPtr AvmClass::construct() const {
    auto instance = std::make_shared<AvmObject>(const_cast<AvmClass *>(this)->shared_from_this());
    for (auto current = this; current; current = current->base.get()) {
        for (const auto &trait : current->info.instanceTraits) {
            if ((trait.kind == 0 || trait.kind == 6) && !trait.name.isEmpty() &&
                !instance->contains(trait.name))
                instance->set(trait.name, std::monostate{});
        }
    }
    return instance;
}

double avmNumber(const AvmValue &value) {
    if (auto number = std::get_if<double>(&value))
        return *number;
    if (auto boolean = std::get_if<bool>(&value))
        return *boolean ? 1. : 0.;
    if (auto string = std::get_if<QString>(&value)) {
        bool ok = false;
        auto result = string->toDouble(&ok);
        return ok ? result : std::numeric_limits<double>::quiet_NaN();
    }
    if (std::holds_alternative<std::nullptr_t>(value))
        return 0.;
    return std::numeric_limits<double>::quiet_NaN();
}

bool avmTruthy(const AvmValue &value) {
    if (std::holds_alternative<std::monostate>(value) ||
        std::holds_alternative<std::nullptr_t>(value))
        return false;
    if (auto boolean = std::get_if<bool>(&value))
        return *boolean;
    if (auto number = std::get_if<double>(&value))
        return *number != 0 && !std::isnan(*number);
    if (auto string = std::get_if<QString>(&value))
        return !string->isEmpty();
    return true;
}

bool avm1ConditionTruthy(const AvmValue &value, uint8_t swfVersion) {
    if (const auto string = std::get_if<QString>(&value)) {
        if (swfVersion > 0 && swfVersion < 7) {
            const auto number = avm1vm::stringNumber(*string, swfVersion);
            return !std::isnan(number) && number != 0.;
        }
        return !string->isEmpty();
    }
    return avmTruthy(value);
}

QString avmString(const AvmValue &value) {
    if (std::holds_alternative<std::monostate>(value))
        return "undefined";
    if (std::holds_alternative<std::nullptr_t>(value))
        return "null";
    if (auto number = std::get_if<double>(&value))
        return QString::number(*number, 'g', 15);
    if (auto boolean = std::get_if<bool>(&value))
        return *boolean ? "true" : "false";
    if (auto string = std::get_if<QString>(&value))
        return *string;
    if (const auto callable = std::get_if<AvmCallablePtr>(&value); callable && *callable)
        return QStringLiteral("[type Function]");
    return "[object Object]";
}

/** Compare values using AVM2 strict equality semantics. */
static bool avmStrictEquals(const AvmValue &lhs, const AvmValue &rhs) {
    if (lhs.index() != rhs.index())
        return false;
    if (std::holds_alternative<std::monostate>(lhs) ||
        std::holds_alternative<std::nullptr_t>(lhs))
        return true;
    if (const auto left = std::get_if<double>(&lhs)) {
        const auto right = std::get<double>(rhs);
        return !std::isnan(*left) && !std::isnan(right) && *left == right;
    }
    if (const auto left = std::get_if<bool>(&lhs))
        return *left == std::get<bool>(rhs);
    if (const auto left = std::get_if<QString>(&lhs))
        return *left == std::get<QString>(rhs);
    if (const auto left = std::get_if<AvmObjectPtr>(&lhs))
        return *left == std::get<AvmObjectPtr>(rhs);
    if (const auto left = std::get_if<AvmCallablePtr>(&lhs))
        return *left == std::get<AvmCallablePtr>(rhs);
    // std::function does not expose callable identity. Treat independently
    // stored function wrappers as distinct until the value model carries it.
    return false;
}

/** Compare primitive AVM2 values using abstract equality. */
static bool avmAbstractEquals(const AvmValue &lhs, const AvmValue &rhs) {
    if (lhs.index() == rhs.index())
        return avmStrictEquals(lhs, rhs);
    if ((std::holds_alternative<std::monostate>(lhs) &&
         std::holds_alternative<std::nullptr_t>(rhs)) ||
        (std::holds_alternative<std::nullptr_t>(lhs) &&
         std::holds_alternative<std::monostate>(rhs)))
        return true;
    if (std::holds_alternative<bool>(lhs))
        return avmAbstractEquals(AvmValue(avmNumber(lhs)), rhs);
    if (std::holds_alternative<bool>(rhs))
        return avmAbstractEquals(lhs, AvmValue(avmNumber(rhs)));
    if ((std::holds_alternative<double>(lhs) && std::holds_alternative<QString>(rhs)) ||
        (std::holds_alternative<QString>(lhs) && std::holds_alternative<double>(rhs))) {
        const auto left = avmNumber(lhs), right = avmNumber(rhs);
        return !std::isnan(left) && !std::isnan(right) && left == right;
    }
    return false;
}

/** Return AVM2 relational comparison for primitive values, or no result for NaN. */
static std::optional<int> avmRelationalCompare(const AvmValue &lhs, const AvmValue &rhs) {
    if (const auto left = std::get_if<QString>(&lhs)) {
        if (const auto right = std::get_if<QString>(&rhs)) {
            const auto order = QString::compare(*left, *right, Qt::CaseSensitive);
            return order < 0 ? -1 : order > 0 ? 1 : 0;
        }
    }
    const auto left = avmNumber(lhs), right = avmNumber(rhs);
    if (std::isnan(left) || std::isnan(right))
        return {};
    return left < right ? -1 : left > right ? 1 : 0;
}

AvmValue avmCall(const AvmValue &value, const std::vector<AvmValue> &args) {
    if (const auto callable = std::get_if<AvmCallablePtr>(&value); callable && *callable)
        return (**callable)(args);
    auto function = std::get_if<AvmFunction>(&value);
    if (!function) {
        if (const auto eventFunction = std::get_if<AvmEventFunction>(&value))
            return (*eventFunction)({});
    }
    if (!function) {
        if (std::holds_alternative<std::monostate>(value) ||
            std::holds_alternative<AvmObjectPtr>(value))
            return 0.; // Keep unresolved optional/native callbacks non-fatal.
        const auto kind = std::holds_alternative<std::monostate>(value) ? "undefined"
                          : std::holds_alternative<std::nullptr_t>(value) ? "null"
                          : std::holds_alternative<double>(value) ? "number"
                          : std::holds_alternative<bool>(value) ? "boolean"
                          : std::holds_alternative<QString>(value) ? "string"
                          : std::holds_alternative<AvmObjectPtr>(value) ? "object"
                          : std::holds_alternative<AvmEventFunction>(value) ? "event function"
                          : std::holds_alternative<AvmCallablePtr>(value) ? "callable"
                                                                             : "constructor";
        fail(QString("AVM2 value is not callable (%1)").arg(kind));
    }
    std::vector<double> numeric;
    numeric.reserve(args.size());
    for (const auto &argument : args)
        numeric.push_back(avmNumber(argument));
    return (*function)(numeric);
}

static AvmValue invokeAvmCall(const AvmValue &value, const std::vector<AvmValue> &args) {
    const auto previous = activeAvmCallArguments;
    activeAvmCallArguments = &args;
    try {
        auto result = avmCall(value, args);
        activeAvmCallArguments = previous;
        return result;
    } catch (...) {
        activeAvmCallArguments = previous;
        throw;
    }
}

static void installEventDispatcherMethods(const AvmObjectPtr &instance) {
    if (!instance)
        return;
    instance->set("addEventListener", AvmFunction([instance](const std::vector<double> &) {
        if (!activeAvmCallArguments || activeAvmCallArguments->size() < 2)
            return 0.;
        const auto &values = *activeAvmCallArguments;
        const auto event = avmString(values[0]);
        if (const auto callback = std::get_if<AvmFunction>(&values[1]))
            instance->addEventListener(event, *callback);
        else if (const auto callback = std::get_if<AvmEventFunction>(&values[1]))
            instance->addEventListener(event, *callback);
        else if (const auto callback = std::get_if<AvmCallablePtr>(&values[1]); callback && *callback)
            instance->addEventListener(event, AvmEventFunction(
                [callback = *callback](const AvmObjectPtr &eventObject) {
                    return avmNumber((*callback)({eventObject}));
                }));
        else
            Logger::global().scoped("avm2.event").debug(
                "ignored non-callable listener for " + event.toStdString());
        Logger::global().scoped("avm2.event").debug("registered " + event.toStdString());
        return 0.;
    }));
    instance->set("removeEventListener", AvmFunction([instance](const std::vector<double> &) {
        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
            instance->removeEventListener(avmString((*activeAvmCallArguments)[0]));
        return 0.;
    }));
    instance->set("dispatchEvent", AvmFunction([instance](const std::vector<double> &) {
        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
            return double(instance->dispatchEvent(avmString((*activeAvmCallArguments)[0])));
        return 0.;
    }));
    instance->set("hasEventListener", AvmFunction([instance](const std::vector<double> &) {
        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
            return instance->hasEventListener(avmString((*activeAvmCallArguments)[0])) ? 1. : 0.;
        return 0.;
    }));
}

// Keep display-list APIs visible during lexical lookup.  The interpreter's
// callproperty path implements the actual child operations, but findpropstrict
// must still resolve these names on the receiver instead of manufacturing a
// global placeholder.  This matters for document-class constructors that call
// addChild before the timeline root is attached to Stage.
static void installDisplayListMethods(const AvmObjectPtr &instance) {
    if (!instance)
        return;
    for (const auto &name : {QString("addChild"), QString("addChildAt"),
                             QString("removeChild"), QString("removeChildAt"),
                             QString("removeChildren"), QString("getChildAt"),
                             QString("getChildIndex"), QString("setChildIndex")}) {
        if (!instance->contains(name))
            instance->set(name, AvmFunction([](const std::vector<double> &) { return 0.; }));
    }
}

static bool isDocumentRoot(const AvmObjectPtr &global, const AvmObjectPtr &object) {
    if (!global)
        return false;
    const auto value = global->get("root");
    const auto root = std::get_if<AvmObjectPtr>(&value);
    return root && *root == object;
}

static bool isOfflineServiceObject(const AvmObjectPtr &object) {
    return object && (avmTruthy(object->get("__offlineService")) ||
                      (object->contains("Start") && object->contains("_-N") &&
                       object->contains("_-bU") && !object->contains("characterId")));
}

static void installOfflineServiceMethods(const AvmObjectPtr &instance) {
    if (!instance)
        return;
    const auto offlineCall = [](const std::vector<double> &) {
        Logger::global().scoped("avm2.offline").debug("ignored unavailable service call");
        return 0.;
    };
    for (const auto &name : {QString("Start"), QString("_-N"), QString("_-bU")})
        if (!instance->contains(name))
            instance->set(name, AvmFunction(offlineCall));
}

static int32_t branchOffset(const QByteArray &code, qsizetype &pc) {
    if (pc < 0 || pc + 3 > code.size()) {
        // Some archived producers leave an unreachable branch opcode as the
        // final byte of a handler. Treat the incomplete operand as a bounded
        // method terminator; the caller's instruction budget still applies.
        pc = code.size();
        return 0;
    }
    const auto b0 = uint8_t(code[pc++]);
    const auto b1 = uint8_t(code[pc++]);
    const auto b2 = uint8_t(code[pc++]);
    uint32_t value = b0 | (uint32_t(b1) << 8) | (uint32_t(b2) << 16);
    if (value & 0x800000)
        value |= 0xff000000;
    return int32_t(value);
}

/** Identify ABC encodings whose complete instruction is just its opcode byte. */
static bool abcOpcodeHasNoOperands(uint8_t opcode) {
    switch (opcode) {
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x07: case 0x09: case 0x0a: case 0x0b:
    case 0x1c: case 0x1d: case 0x1e: case 0x1f:
    case 0x20: case 0x21: case 0x23: case 0x26: case 0x27: case 0x28:
    case 0x29: case 0x2a: case 0x2b: case 0x30: case 0x34:
    case 0x35: case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a:
    case 0x3b: case 0x3c: case 0x3d: case 0x3e:
    case 0x47: case 0x48:
    case 0x50: case 0x51: case 0x52: case 0x57: case 0x64: case 0x69: case 0x6b:
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76:
    case 0x77: case 0x78:
    case 0x79: case 0x7a: case 0x7b:
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x87: case 0x88:
    case 0x89: case 0x8a: case 0x90: case 0x91: case 0x93: case 0x95: case 0x96:
    case 0x97: case 0x98:
    case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6:
    case 0xa7: case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xac: case 0xad:
    case 0xae: case 0xaf: case 0xb0: case 0xb1: case 0xb3: case 0xb4:
    case 0xc0: case 0xc1: case 0xc4: case 0xc5: case 0xc6: case 0xc7:
    case 0xd0: case 0xd1: case 0xd2: case 0xd3: case 0xd4: case 0xd5: case 0xd6:
    case 0xd7: case 0xd8:
    case 0xdf: case 0xe0: case 0xe1: case 0xe2: case 0xe3: case 0xe4: case 0xe5:
    case 0xe6: case 0xe7: case 0xe9: case 0xea: case 0xf3: case 0xf5:
        return true;
    default:
        return false;
    }
}

/** Decode instruction starts and operand spans before caching an ABC program. */
static bool decodeAbcInstructionSpans(
    const QByteArray &code, std::vector<VmInstructionSpan> &instructions,
    std::vector<uint32_t> &instructionIndexByOffset,
    std::vector<int32_t> &branchTableOffsets,
    std::vector<uint32_t> &branchTableTargetIndices, size_t maxMetadataBytes) {
    if (uint64_t(code.size()) >= UINT32_MAX)
        return false;

    const auto codeSize = size_t(code.size());
    if (codeSize > maxMetadataBytes / sizeof(uint32_t))
        return false;
    const auto offsetMapBytes = codeSize * sizeof(uint32_t);
    instructions.clear();
    branchTableOffsets.clear();
    branchTableTargetIndices.clear();
    instructions.reserve(std::min(codeSize / 2 + 1,
                                  (maxMetadataBytes - offsetMapBytes) /
                                      sizeof(VmInstructionSpan)));
    instructionIndexByOffset.assign(codeSize, UINT32_MAX);
    if (instructionIndexByOffset.capacity() > maxMetadataBytes / sizeof(uint32_t) ||
        instructions.capacity() >
            (maxMetadataBytes - offsetMapBytes) / sizeof(VmInstructionSpan))
        return false;

    qsizetype offset = 0;
    while (offset < code.size()) {
        const auto instructionOffset = offset;
        const auto opcode = uint8_t(code[offset++]);
        const auto operandOffset = offset;
        std::array<uint32_t, 4> sourceOperands{};
        uint8_t sourceOperandCount = 0;
        const auto branchTableOffset = uint32_t(branchTableOffsets.size());
        uint32_t branchTableCount = 0;
        const auto recordOperand = [&sourceOperands, &sourceOperandCount](uint32_t value) {
            if (sourceOperandCount >= sourceOperands.size())
                fail("Too many operands in one ABC instruction");
            sourceOperands[sourceOperandCount++] = value;
        };
        const auto consumeVar = [&code, &offset, &recordOperand](unsigned width = 30) {
            VarintReader reader(code, offset);
            const auto value = reader.var(width);
            offset += reader.pos;
            recordOperand(value);
        };
        const auto consumeByteOperand = [&code, &offset, &recordOperand] {
            if (offset >= code.size())
                fail("Truncated ABC byte operand");
            recordOperand(uint8_t(code[offset++]));
        };
        const auto readS24 = [&code, &offset] {
            if (offset + 3 > code.size())
                fail("Truncated ABC branch operand");
            uint32_t bits = uint8_t(code[offset]) |
                            (uint32_t(uint8_t(code[offset + 1])) << 8) |
                            (uint32_t(uint8_t(code[offset + 2])) << 16);
            offset += 3;
            if (bits & 0x800000u)
                bits |= 0xff000000u;
            return bits < 0x80000000u
                       ? int32_t(bits)
                       : int32_t(int64_t(bits) - int64_t(0x100000000ull));
        };
        const auto consumeS24 = [&readS24, &recordOperand] {
            recordOperand(uint32_t(readS24()));
        };

        if (opcode >= 0x0c && opcode <= 0x1a) {
            consumeS24();
        } else {
            switch (opcode) {
            case 0x1b: { // lookupswitch: default S24, U30 case count, then count+1 S24s
                consumeS24();
                VarintReader countReader(code, offset);
                const auto caseCount = countReader.var();
                offset += countReader.pos;
                recordOperand(caseCount);
                const auto entryCount = uint64_t(caseCount) + 1;
                if (entryCount > uint64_t(code.size() - offset) / 3)
                    fail("Truncated ABC lookupswitch table");
                if (entryCount > UINT32_MAX - branchTableOffsets.size())
                    return false;
                branchTableCount = uint32_t(entryCount);
                for (uint64_t entry = 0; entry < entryCount; ++entry) {
                    branchTableOffsets.push_back(readS24());
                    branchTableTargetIndices.push_back(UINT32_MAX);
                    const auto instructionBytes = instructions.capacity() * sizeof(VmInstructionSpan);
                    const auto indexBytes = instructionIndexByOffset.capacity() * sizeof(uint32_t);
                    if (instructionBytes > maxMetadataBytes - indexBytes ||
                        branchTableOffsets.capacity() * sizeof(int32_t) >
                            maxMetadataBytes - instructionBytes - indexBytes ||
                        branchTableTargetIndices.capacity() * sizeof(uint32_t) >
                            maxMetadataBytes - instructionBytes - indexBytes -
                                branchTableOffsets.capacity() * sizeof(int32_t))
                        return false;
                }
                break;
            }
            case 0x04: // getsuper
            case 0x05: // setsuper
            case 0x06: // dxns
            case 0x08: // kill
            case 0x22: // pushfloat
            case 0x25: // pushshort (producer dialects use U32-width varints)
            case 0x2c: // pushstring
            case 0x2d: // pushint
            case 0x2e: // pushuint
            case 0x2f: // pushdouble
            case 0x31: // pushnamespace
            case 0x33: // pushdecimal
            case 0x54: // pushfloat4
            case 0x40: // newfunction
            case 0x41: // call
            case 0x42: // construct
            case 0x49: // constructsuper
            case 0x53: // applytype
            case 0x55: // newobject
            case 0x56: // newarray
            case 0x58: // newclass
            case 0x59: // getdescendants
            case 0x5a: // newcatch
            case 0x5b: // findpropglobalstrict
            case 0x5c: // findpropglobal
            case 0x5d: // findpropstrict
            case 0x5e: // findproperty
            case 0x5f: // finddef
            case 0x60: // getlex
            case 0x61: // setproperty
            case 0x62: // getlocal
            case 0x63: // setlocal
            case 0x67: // getouterscope
            case 0xd9: // producer wide spelling of getouterscope
            case 0x66: // getproperty
            case 0x68: // initproperty
            case 0x6a: // deleteproperty
            case 0x6c: // getslot
            case 0xdb: // producer wide spelling of getslot
            case 0x6d: // setslot
            case 0xdc: // producer wide spelling of setslot
            case 0x6e: // getglobalslot
            case 0xdd: // producer wide spelling of getglobalslot
            case 0x6f: // setglobalslot
            case 0xde: // producer wide spelling of setglobalslot
            case 0x80: // coerce
            case 0x86: // astype
            case 0x8f: // negate_p
            case 0x92: // inclocal
            case 0x94: // declocal
            case 0xb2: // istype
            case 0xb5: // add_p
            case 0xb6: // subtract_p
            case 0xb7: // multiply_p
            case 0xb8: // divide_p
            case 0xb9: // modulo_p
            case 0xc2: // inclocal_i
            case 0xc3: // declocal_i
            case 0xeb: // producer spelling of declocal_i
            case 0xed: // producer spelling of declocal
            case 0xe8: // producer spelling of istype
                consumeVar(opcode == 0x25 ? 32 : 30);
                break;
            case 0x43: // callmethod
            case 0x44: // callstatic
            case 0x45: // callsuper
            case 0x46: // callproperty
            case 0x4a: // constructprop
            case 0x4b: // callsuperid
            case 0x4c: // callproplex
            case 0x4d: // callinterface
            case 0x4e: // callsupervoid
            case 0x4f: // callpropvoid
            case 0x32: // hasnext2
                consumeVar();
                consumeVar();
                break;
            case 0x24: // pushbyte
            case 0x65: // getscopeobject
                consumeByteOperand();
                break;
            case 0xef: // debug: U8, U30, U8, U30
                consumeByteOperand();
                consumeVar();
                consumeByteOperand();
                consumeVar();
                break;
            case 0xf0: // debugline
            case 0xf1: // debugfile
            case 0xf2: // bkptline
                consumeVar();
                break;
            default:
                if (!abcOpcodeHasNoOperands(opcode))
                    return false;
                break;
            }
        }

        if (instructions.size() >= UINT32_MAX ||
            instructions.size() + 1 >
                (maxMetadataBytes - offsetMapBytes) / sizeof(VmInstructionSpan))
            return false;
        const auto index = uint32_t(instructions.size());
        instructionIndexByOffset[size_t(instructionOffset)] = index;
        auto instruction = lowerAbcInstruction(
            lowerAbcOpcode(opcode), opcode, uint32_t(instructionOffset));
        instruction.sourceOperands = sourceOperands;
        instruction.sourceOperandCount = sourceOperandCount;
        if (sourceOperandCount == 1)
            instruction.immediate = sourceOperands[0];
        instructions.push_back({std::move(instruction), uint32_t(operandOffset),
                                uint32_t(offset), branchTableOffset,
                                branchTableCount});
        if (instructions.capacity() >
            (maxMetadataBytes - offsetMapBytes) / sizeof(VmInstructionSpan))
            return false;
        const auto instructionBytes = instructions.capacity() * sizeof(VmInstructionSpan);
        const auto indexBytes = instructionIndexByOffset.capacity() * sizeof(uint32_t);
        if (instructionBytes > maxMetadataBytes - indexBytes ||
            branchTableOffsets.capacity() * sizeof(int32_t) >
                maxMetadataBytes - instructionBytes - indexBytes ||
            branchTableTargetIndices.capacity() * sizeof(uint32_t) >
                maxMetadataBytes - instructionBytes - indexBytes -
                    branchTableOffsets.capacity() * sizeof(int32_t))
            return false;
    }
    for (auto &span : instructions) {
        const auto opcode = span.instruction.sourceOpcode;
        if (opcode == 0x1b && span.instruction.sourceOperandCount >= 2) {
            const auto defaultBits = span.instruction.sourceOperands[0];
            const auto defaultOffset = defaultBits < 0x80000000u
                                           ? int64_t(defaultBits)
                                           : int64_t(defaultBits) -
                                                 int64_t(0x100000000ull);
            const auto defaultTarget = int64_t(span.instruction.sourceOffset) +
                                       defaultOffset;
            if (defaultTarget < 0 || defaultTarget >= int64_t(codeSize)) {
                span.instruction.branchTarget = VmBranchTarget::Invalid;
            } else {
                const auto targetIndex = instructionIndexByOffset[size_t(defaultTarget)];
                if (targetIndex != UINT32_MAX) {
                    span.instruction.branchTarget = VmBranchTarget::Instruction;
                    span.instruction.branchTargetIndex = targetIndex;
                }
            }
            if (span.branchTableOffset > branchTableOffsets.size() ||
                span.branchTableCount > branchTableOffsets.size() - span.branchTableOffset ||
                span.branchTableOffset > branchTableTargetIndices.size() ||
                span.branchTableCount >
                    branchTableTargetIndices.size() - span.branchTableOffset)
                return false;
            for (uint32_t entry = 0; entry < span.branchTableCount; ++entry) {
                const auto tableIndex = span.branchTableOffset + entry;
                const auto target = int64_t(span.instruction.sourceOffset) +
                                    branchTableOffsets[tableIndex];
                if (target < 0 || target >= int64_t(codeSize))
                    continue;
                const auto targetIndex = instructionIndexByOffset[size_t(target)];
                if (targetIndex != UINT32_MAX)
                    branchTableTargetIndices[tableIndex] = targetIndex;
            }
            continue;
        }
        if (opcode != 0x10 && (opcode < 0x0c || opcode > 0x1a))
            continue;
        if (span.instruction.sourceOperandCount != 1)
            continue;
        const auto bits = span.instruction.sourceOperands[0];
        const auto offset = bits < 0x80000000u
                                ? int64_t(bits)
                                : int64_t(bits) - int64_t(0x100000000ull);
        const auto target = int64_t(span.nextOffset) + offset;
        if (target < 0 || target > int64_t(codeSize)) {
            span.instruction.branchTarget = VmBranchTarget::Invalid;
            continue;
        }
        if (target == int64_t(codeSize)) {
            span.instruction.branchTarget = VmBranchTarget::End;
            span.instruction.branchTargetOffset = uint32_t(codeSize);
            continue;
        }
        const auto targetIndex = instructionIndexByOffset[size_t(target)];
        if (targetIndex == UINT32_MAX)
            continue;
        span.instruction.branchTarget = VmBranchTarget::Instruction;
        span.instruction.branchTargetIndex = targetIndex;
        span.instruction.branchTargetOffset = uint32_t(target);
    }
    return true;
}

void Avm2Interpreter::setInstructionMetricsEnabled(bool enabled) const {
    instructionMetricsEnabled = enabled;
    for (const auto &runtimeGroup : nestedRuntimes)
        for (const auto &runtime : runtimeGroup)
            if (runtime)
                runtime->setInstructionMetricsEnabled(enabled);
}

uint64_t Avm2Interpreter::instructionDispatchCount() const {
    auto count = instructionDispatches;
    for (const auto &runtimeGroup : nestedRuntimes)
        for (const auto &runtime : runtimeGroup)
            if (runtime)
                count += runtime->instructionDispatchCount();
    return count;
}

std::shared_ptr<const Avm2Interpreter::AbcVmProgram>
Avm2Interpreter::programFor(const Body &body) const {
    constexpr size_t maxProgramEntries = 4096;
    constexpr size_t maxProgramBytes = 16 * 1024 * 1024;

    const auto *key = body.code.constData();
    {
        std::lock_guard<std::mutex> lock(programCacheMutex);
        const auto found = programCache.find(key);
        if (found != programCache.end() && found->second->sourceCode == body.code)
            return found->second;
        if (programCache.size() >= maxProgramEntries ||
            programCacheBytes >= maxProgramBytes)
            return {};
    }

    auto program = std::make_shared<AbcVmProgram>();
    // QByteArray is implicitly shared; retaining it keeps the cache key's
    // backing storage alive without duplicating the source method bytes.
    program->sourceCode = body.code;
    try {
        if (!decodeAbcInstructionSpans(body.code, program->instructions,
                                       program->instructionIndexByOffset,
                                       program->branchTableOffsets,
                                       program->branchTableTargetIndices,
                                       maxProgramBytes))
            program->instructionStreamValid = false;
    } catch (const std::exception &) {
        // Keep malformed or not-yet-described dialect forms on the established
        // bytecode interpreter path until their boundaries are known exactly.
        program->instructionStreamValid = false;
    }
    if (!program->instructionStreamValid) {
        std::vector<VmInstructionSpan>().swap(program->instructions);
        std::vector<uint32_t>().swap(program->instructionIndexByOffset);
        std::vector<int32_t>().swap(program->branchTableOffsets);
        std::vector<uint32_t>().swap(program->branchTableTargetIndices);
    }
    program->metadataBytes =
        program->instructions.capacity() * sizeof(VmInstructionSpan) +
        program->instructionIndexByOffset.capacity() * sizeof(uint32_t) +
        program->branchTableOffsets.capacity() * sizeof(int32_t) +
        program->branchTableTargetIndices.capacity() * sizeof(uint32_t);

    std::lock_guard<std::mutex> lock(programCacheMutex);
    const auto found = programCache.find(key);
    if (found != programCache.end() && found->second->sourceCode == body.code)
        return found->second;
    if (programCache.size() < maxProgramEntries &&
        program->metadataBytes <= maxProgramBytes - programCacheBytes) {
        programCache.emplace(key, program);
        programCacheBytes += program->metadataBytes;
    }
    return program;
}

AvmValue Avm2Interpreter::run(const Body &body, const std::vector<AvmValue> &args,
                              AvmObjectPtr receiver, uint64_t instructionBudget) const {
    const bool traceTimelineEnabled = NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE");
    const bool traceTraitsEnabled = NSR_TRACE_ENABLED("NSR_TRACE_TRAITS");
    const bool traceCallsEnabled = NSR_TRACE_ENABLED("NSR_TRACE_CALLS");
    const bool traceProviderEnabled = NSR_TRACE_ENABLED("NSR_TRACE_PROVIDER");
    const bool traceScopeObjectEnabled = NSR_TRACE_ENABLED("NSR_TRACE_SCOPEOBJECT");
    const bool traceOfflineEnabled = NSR_TRACE_ENABLED("NSR_TRACE_OFFLINE");
    const auto tracePropertyFilter = NSR_TRACE_VALUE("NSR_TRACE_PROPERTY");
    const auto traceResultPropertyFilter = NSR_TRACE_VALUE("NSR_TRACE_RESULT_PROPERTY");
    const auto traceClassLinkageName = NSR_TRACE_VALUE("NSR_TRACE_CLASS_LINKAGE");
    // The parser records the number of exception entries, but the compact
    // runtime does not yet expose their handler ranges. Execute the normal
    // path instead of rejecting the whole method up front; this is valid for
    // handlers that do not throw and lets event callbacks in older games run.
    const auto variadicMethod = body.method < abc.methods.size() &&
                                (abc.methods[body.method].flags & (0x01 | 0x04));
    if (args.size() > body.locals && !variadicMethod)
        fail("Too many AVM2 arguments");
    auto global = globalState;
    const auto initializeRuntime = !global;
    if (initializeRuntime)
        global = std::make_shared<AvmObject>();
    std::vector<AvmValue> locals(body.locals);
    if (!locals.empty())
        locals[0] = receiver ? AvmValue(receiver) : AvmValue(global);
    else if (receiver)
        fail("AVM2 receiver has no local register");
    for (size_t i = 0; i < args.size() && i + 1 < locals.size(); ++i)
        locals[i + 1] = args[i];
    std::vector<AvmValue> stack;
    // maxStack is decoded from the ABC method header. Reserve the usual small
    // operand stacks up front so the dispatch loop avoids repeated growth;
    // cap the hint so unusually large declarations do not force a large
    // allocation for every short-lived callback invocation.
    stack.reserve(std::min<uint32_t>(body.maxStack, 256));
    std::vector<AvmObjectPtr> scopes{global};
    // Method bodies commonly resolve inherited MovieClip APIs (such as
    // addFrameScript) through findpropstrict/getlex rather than an explicit
    // getlocal0. Include the receiver as the innermost scope so those traits
    // resolve with normal instance shadowing semantics.
    if (receiver) {
        if (receiver->type() && global) {
            const auto classValue = global->get(receiver->type()->metadata().name);
            if (const auto classObject = std::get_if<AvmObjectPtr>(&classValue);
                classObject && *classObject)
                scopes.push_back(*classObject);
        }
        scopes.push_back(receiver);
    }
    if (body.method < abc.methods.size() &&
        (abc.methods[body.method].flags & (0x01 | 0x04))) {
        // NEED_ARGUMENTS and NEED_REST expose a per-call array-like object.
        // Keep it in the method scope so nested calls cannot overwrite the
        // caller's view through the shared global object.
        auto arguments = std::make_shared<AvmObject>();
        arguments->set("length", double(args.size()));
        for (size_t i = 0; i < args.size(); ++i)
            arguments->set(QString::number(i), args[i]);
        arguments->set("callee", std::monostate{});
        auto argumentScope = std::make_shared<AvmObject>();
        argumentScope->set("arguments", std::move(arguments));
        scopes.push_back(std::move(argumentScope));
    }
    auto &classes = runtimeClasses;
    if (initializeRuntime)
        classes.reserve(abc.classInfo.size());
    if (initializeRuntime)
        for (const auto &metadata : abc.classInfo) {
            AvmClassPtr base;
            for (const auto &candidate : classes)
                if (candidate->metadata().name == metadata.base) {
                    base = candidate;
                    break;
                }
            if (traceClassLinkageName == metadata.name) {
                const auto baseValue = global ? global->get(metadata.base) : AvmValue{};
                const auto baseObject = std::get_if<AvmObjectPtr>(&baseValue);
                const auto constructorValue = baseObject && *baseObject
                                                  ? (*baseObject)->get("__construct")
                                                  : AvmValue{};
                Logger::global().scoped("avm2.linkage").debug(
                    "class=" + metadata.name.toStdString() +
                    " declaredBase=" + metadata.base.toStdString() +
                    " resolvedBase=" +
                    (base ? base->metadata().name.toStdString() : "<none>") +
                    " globalBaseKind=" + std::to_string(baseValue.index()) +
                    " globalBaseConstructorKind=" + std::to_string(constructorValue.index()));
            }
            classes.push_back(std::make_shared<AvmClass>(metadata, std::move(base)));
        }
    if (initializeRuntime)
        for (const auto &klass : classes) {
            auto classObject = std::make_shared<AvmObject>();
            auto classCopy = klass;
            classObject->set(
                "__construct", AvmConstructor([this, classCopy, traceTraitsEnabled, traceCallsEnabled,
                                                traceTimelineEnabled] {
                    auto instance = classCopy->construct();
                    if (classCopy->metadata().name == documentClassBeingBootstrapped && stageObject) {
                        // Flash exposes stage to the document class constructor. Keep the root
                        // logically offstage until construction completes so addedToStage events
                        // still run after listeners have been installed.
                        instance->set("stage", stageObject);
                        instance->set("__provisionalStage", true);
                    }
                    eventTargets.push_back(instance);
                    installDisplayListMethods(instance);
                    const auto baseName = classCopy->metadata().base;
                    /**
                     * Recognize display classes even when Flash's native base
                     * type is recorded as a name rather than an ABC AvmClass.
                     */
                    const auto isDisplayObjectName = [](QString name) {
                        if (name.contains("::"))
                            name = name.section("::", -1);
                        return name == "DisplayObject" || name == "InteractiveObject" ||
                               name == "DisplayObjectContainer" || name == "Sprite" ||
                               name == "Shape" || name == "Bitmap" || name == "MovieClip" ||
                               name == "SimpleButton" || name == "Stage" || name == "Loader";
                    };
                    bool displayObjectClass = false;
                    for (auto current = classCopy; current; current = current->parent()) {
                        if (isDisplayObjectName(current->metadata().name) ||
                            isDisplayObjectName(current->metadata().base)) {
                            displayObjectClass = true;
                            break;
                        }
                    }
                    if (displayObjectClass) {
                        instance->set("x", 0.);
                        instance->set("y", 0.);
                        instance->set("scaleX", 1.);
                        instance->set("scaleY", 1.);
                        instance->set("rotation", 0.);
                        instance->set("alpha", 1.);
                        instance->set("visible", true);
                        instance->set("mouseEnabled", true);
                        instance->set("width", 0.);
                        instance->set("height", 0.);
                        instance->set("hitTestPoint", AvmFunction([instance](const std::vector<double> &v) {
                            if (v.size() < 2 || !avmTruthy(instance->get("visible")))
                                return 0.;
                            const auto w = std::abs(avmNumber(instance->get("width")) *
                                                    avmNumber(instance->get("scaleX")));
                            const auto h = std::abs(avmNumber(instance->get("height")) *
                                                    avmNumber(instance->get("scaleY")));
                            const auto dx = avmNumber(v[0]) - avmNumber(instance->get("x"));
                            const auto dy = avmNumber(v[1]) - avmNumber(instance->get("y"));
                            return (dx >= 0. && dx <= w && dy >= 0. && dy <= h) ? 1. : 0.;
                        }));
                    }
                    auto linkedSymbol = linkedSymbols.constFind(classCopy->metadata().name);
                    if (linkedSymbol == linkedSymbols.cend()) {
                        auto shortName = classCopy->metadata().name;
                        const auto separator = shortName.lastIndexOf("::");
                        if (separator >= 0)
                            shortName = shortName.mid(separator + 2);
                        linkedSymbol = linkedSymbols.constFind(shortName);
                    }
                    if (linkedSymbol != linkedSymbols.cend()) {
                        instance->set("characterId", double(linkedSymbol->characterId));
                        instance->set("width", linkedSymbol->bounds.width());
                        instance->set("height", linkedSymbol->bounds.height());
                    }
                    if (classCopy->inherits("MovieClip") ||
                        classCopy->inherits("flash.display::MovieClip") ||
                        baseName.endsWith("MovieClip")) {
                        instance->set("addFrameScript", AvmFunction([](const std::vector<double> &) {
                            return 0.;
                        }));
                        instance->set("currentFrame", 1.);
                        instance->set("playing", true);
                        instance->set("stop", AvmFunction([instance, traceTimelineEnabled](const std::vector<double> &) {
                            if (traceTimelineEnabled)
                                Logger::global().scoped("avm2.timeline").debug(
                                    "stop instance=" +
                                    std::to_string(avmNumber(instance->get("characterId"))) +
                                    " name=" + avmString(instance->get("name")).toStdString());
                            instance->set("playing", false);
                            instance->set("__timelineExplicitFrame", true);
                            return 0.;
                        }));
                        instance->set("play", AvmFunction([instance](const std::vector<double> &) {
                            instance->set("playing", true);
                            instance->set("__timelineExplicitFrame", true);
                            return 0.;
                        }));
                        instance->set("gotoAndStop",
                                      AvmFunction([this, instance](const std::vector<double> &v) {
                                          if (v.empty())
                                              return 0.;
                                          instance->set("currentFrame", std::max(1., v[0]));
                                          instance->set("__timelineExplicitFrame", true);
                                          instance->set("playing", false);
                                          if (isDocumentRoot(globalState, instance))
                                              requestedFrame = uint64_t(std::max(1., v[0])) - 1;
                                          return 0.;
                                      }));
                        instance->set("gotoAndPlay",
                                      AvmFunction([this, instance](const std::vector<double> &v) {
                                          if (v.empty())
                                              return 0.;
                                          instance->set("currentFrame", std::max(1., v[0]));
                                          instance->set("__timelineExplicitFrame", true);
                                          instance->set("playing", true);
                                          if (isDocumentRoot(globalState, instance))
                                              requestedFrame = uint64_t(std::max(1., v[0])) - 1;
                                          return 0.;
                                      }));
                    }
                    // Every DisplayObject/EventDispatcher instance exposes
                    // these methods, including user document classes whose
                    // ABC does not repeat the inherited native traits.
                    instance->set("addEventListener", AvmFunction([instance](const std::vector<double> &) {
                        if (!activeAvmCallArguments || activeAvmCallArguments->size() < 2)
                            return 0.;
                        const auto &values = *activeAvmCallArguments;
                        const auto event = avmString(values[0]);
                        if (const auto callback = std::get_if<AvmFunction>(&values[1]))
                            instance->addEventListener(event, *callback);
                        else if (const auto callback = std::get_if<AvmEventFunction>(&values[1]))
                            instance->addEventListener(event, *callback);
                        else if (const auto callback = std::get_if<AvmCallablePtr>(&values[1]);
                                 callback && *callback)
                            instance->addEventListener(event, AvmEventFunction(
                                [callback = *callback](const AvmObjectPtr &eventObject) {
                                    return avmNumber((*callback)({eventObject}));
                                }));
                        else
                            Logger::global().scoped("avm2.event").debug(
                                "ignored non-callable listener for " + event.toStdString());
                        Logger::global().scoped("avm2.event").debug(
                            "registered " + event.toStdString());
                        return 0.;
                    }));
                    instance->set("removeEventListener", AvmFunction([instance](const std::vector<double> &) {
                        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
                            instance->removeEventListener(avmString((*activeAvmCallArguments)[0]));
                        return 0.;
                    }));
                    instance->set("dispatchEvent", AvmFunction([instance](const std::vector<double> &) {
                        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
                            return double(instance->dispatchEvent(avmString((*activeAvmCallArguments)[0])));
                        return 0.;
                    }));
                    instance->set("hasEventListener", AvmFunction([instance](const std::vector<double> &) {
                        if (activeAvmCallArguments && !activeAvmCallArguments->empty())
                            return instance->hasEventListener(avmString((*activeAvmCallArguments)[0])) ? 1. : 0.;
                        return 0.;
                    }));
                    std::vector<AvmClassPtr> instanceTraitHierarchy;
                    for (auto current = classCopy; current; current = current->parent())
                        instanceTraitHierarchy.push_back(current);
                    // Install inherited traits first so the most-derived class
                    // wins when it overrides a method with the same name.
                    for (auto classIt = instanceTraitHierarchy.rbegin();
                         classIt != instanceTraitHierarchy.rend(); ++classIt) {
                        const auto &current = *classIt;
                        for (const auto &trait : current->metadata().instanceTraits) {
                            if (traceTraitsEnabled)
                                Logger::global().scoped("avm2.trace").debug(
                                    "class " + classCopy->metadata().name.toStdString() +
                                    " trait " + trait.name.toStdString() +
                                    " kind=" + std::to_string(trait.kind) +
                                    " slot=" + std::to_string(trait.slot) +
                                    " type=" +
                                    (trait.type < abc.names.size()
                                         ? abc.names[trait.type].toStdString()
                                         : std::string("<invalid>")) +
                                    " value=" + std::to_string(trait.value));
                            if ((trait.kind != 1 && trait.kind != 2 && trait.kind != 3 && trait.kind != 5) ||
                                trait.name.isEmpty())
                                continue;
                            auto method = std::find_if(abc.bodies.begin(), abc.bodies.end(),
                                                       [id = trait.value](const Body &candidate) {
                                                           return candidate.method == id;
                                                       });
                            if (method == abc.bodies.end())
                                continue;
                    const auto *body = &*method;
                            const auto ownerClass = current->metadata().name;
                            const auto ownerAbc = abc.name;
                            auto callable = std::make_shared<AvmCallable>(
                                [this, body, instance, ownerClass, ownerAbc,
                                 traceCallsEnabled,
                                 traitName = trait.name](const std::vector<AvmValue> &values) {
                                    if (traceCallsEnabled)
                                        Logger::global().scoped("avm2.trace").debug(
                                            "invoke trait abc=" + ownerAbc.toStdString() +
                                            " class=" + ownerClass.toStdString() +
                                            " name=" + traitName.toStdString() +
                                            " method=" + std::to_string(body->method) +
                                            " args=" + std::to_string(values.size()));
                                    try {
                                        return run(*body, values, instance);
                                    } catch (const std::exception &error) {
                                        Logger::global().scoped("avm2.bootstrap").debug(
                                            "trait method " + std::to_string(body->method) +
                                            " failed: " + error.what());
                                        throw;
                                    }
                                });
                            instance->set(trait.name, callable);
                            const auto separator = trait.name.lastIndexOf("::");
                            if (separator >= 0 && separator + 2 < trait.name.size())
                                instance->set(trait.name.mid(separator + 2), std::move(callable));
                        }
                    }
                    const auto initializer = classCopy->metadata().instanceInitializer;
                    auto body = std::find_if(abc.bodies.begin(), abc.bodies.end(),
                                             [initializer](const Body &candidate) {
                                                 return candidate.method == initializer;
                                             });
                    if (body != abc.bodies.end()) {
                        try {
                            run(*body, {}, instance);
                            Logger::global().scoped("avm2.bootstrap").debug(
                                "constructed " + classCopy->metadata().name.toStdString() +
                                " initializer=" + std::to_string(initializer) +
                                " listeners=" + instance->eventListenerNames().join(", ").toStdString());
                        } catch (const std::exception &error) {
                            Logger::global().scoped("avm2.bootstrap").debug(
                                "initializer " + std::to_string(body->method) +
                                " failed (locals=" + std::to_string(body->locals) + "): " +
                                error.what());
                            // A partially supported constructor must not
                            // prevent the document root from existing.  The
                            // listener registrations and fields established
                            // before the unsupported opcode remain useful to
                            // the launcher, while the scoped log preserves
                            // the exact compatibility gap.
                        }
                    }
                    return instance;
                }));
            // Static slots must exist before class initializers or script
            // initializers execute. Static accessors also need the class object
            // as their receiver so getlex can resolve private static traits.
            for (const auto &trait : classCopy->metadata().classTraits) {
                if (traceTraitsEnabled)
                    Logger::global().scoped("avm2.trace").debug(
                        "class " + classCopy->metadata().name.toStdString() +
                        " static trait " + trait.name.toStdString() +
                        " kind=" + std::to_string(trait.kind) +
                        " slot=" + std::to_string(trait.slot) +
                        " type=" + (trait.type < abc.names.size()
                                        ? abc.names[trait.type].toStdString()
                                        : std::string("<invalid>")) +
                        " value=" + std::to_string(trait.value));
                if ((trait.kind != 0 && trait.kind != 6) || trait.name.isEmpty())
                    continue;
                auto value = AvmValue(std::monostate{});
                if (trait.value) {
                    switch (trait.valueKind) {
                    case 0x01:
                        if (trait.value < abc.strings.size())
                            value = abc.strings[trait.value];
                        break;
                    case 0x03:
                        if (trait.value < abc.ints.size())
                            value = double(abc.ints[trait.value]);
                        break;
                    case 0x04:
                        if (trait.value < abc.uints.size())
                            value = double(abc.uints[trait.value]);
                        break;
                    case 0x06:
                        if (trait.value < abc.doubles.size())
                            value = abc.doubles[trait.value];
                        break;
                    case 0x0a:
                        value = false;
                        break;
                    case 0x0b:
                        value = true;
                        break;
                    case 0x0c:
                        value = std::monostate{};
                        break;
                    default:
                        break;
                    }
                } else if (trait.type < abc.names.size()) {
                    auto type = abc.names[trait.type];
                    if (type.contains("::"))
                        type = type.section("::", -1);
                    if (type == "int" || type == "uint")
                        value = 0.;
                    else if (type == "Number")
                        value = std::numeric_limits<double>::quiet_NaN();
                    else if (type == "Boolean")
                        value = false;
                }
                classObject->set(trait.name, value);
                const auto separator = trait.name.lastIndexOf("::");
                if (separator >= 0 && separator + 2 < trait.name.size()) {
                    const auto shortName = trait.name.mid(separator + 2);
                    if (!classObject->contains(shortName))
                        classObject->set(shortName, std::move(value));
                }
            }
            // Static traits live on the class object itself. Older games use
            // these methods during ABC startup to install global listeners or
            // configure display defaults before the document class is made.
            for (auto current = classCopy; current; current = current->parent()) {
                for (const auto &trait : current->metadata().classTraits) {
                    if ((trait.kind != 1 && trait.kind != 2 && trait.kind != 3) ||
                        trait.name.isEmpty())
                        continue;
                    auto method = std::find_if(abc.bodies.begin(), abc.bodies.end(),
                                               [id = trait.value](const Body &candidate) {
                                                   return candidate.method == id;
                                               });
                    if (method == abc.bodies.end())
                        continue;
                    const auto *body = &*method;
                    const auto ownerClass = current->metadata().name;
                    classObject->set(trait.name, std::make_shared<AvmCallable>(
                        [this, body, classObject, ownerClass, traceCallsEnabled,
                         traitName = trait.name](const std::vector<AvmValue> &values) {
                            if (traceCallsEnabled)
                                Logger::global().scoped("avm2.trace").debug(
                                    "invoke static trait class=" + ownerClass.toStdString() +
                                    " name=" + traitName.toStdString() + " method=" +
                                    std::to_string(body->method) +
                                    " args=" + std::to_string(values.size()));
                            return run(*body, values, classObject);
                        }));
                }
            }
            const auto qualifiedName = klass->metadata().name;
            global->set(qualifiedName, classObject);
            // ABC multinames retain their namespace (for example
            // flash.display::MovieClip), while many old SWFs refer to the
            // same class through its unqualified name. Keep both spellings
            // pointing at the same object so lookup remains deterministic.
            const auto separator = qualifiedName.lastIndexOf("::");
            if (separator >= 0 && separator + 2 < qualifiedName.size())
                global->set(qualifiedName.mid(separator + 2), std::move(classObject));
        }
    auto installBuiltin = [&global](const QString &name) {
        auto object = std::make_shared<AvmObject>();
        object->set("__construct", AvmConstructor([] { return std::make_shared<AvmObject>(); }));
        global->set(name, std::move(object));
    };
    for (const auto &name : {QString("Object"), QString("Class"), QString("Function"),
                             QString("Array"), QString("String"), QString("Number"), QString("int"),
                             QString("uint"), QString("Boolean"), QString("Vector"), QString("Date"),
                             QString("XML"), QString("XMLList"), QString("Error"),
                             QString("TypeError"), QString("ReferenceError"),
                             QString("ArgumentError")})
        if (!global->contains(name)) {
            installBuiltin(name);
            if (name == "Vector")
                for (const auto &suffix :
                     {QString("int"), QString("uint"), QString("double"), QString("Object")})
                    global->set("__AS3__.vec::Vector.<" + suffix + ">", global->get(name));
        }

    for (const auto &name : {QString("XML"), QString("XMLList")}) {
        const auto value = global->get(name);
        if (const auto klass = std::get_if<AvmObjectPtr>(&value); klass && *klass)
            (*klass)->set("__construct", AvmConstructor([] {
                return std::make_shared<AvmObject>();
            }));
    }

    // Small, side-effect-free compatibility classes used by older Flash
    // games. Their instances are ordinary AVM objects, so scripts can store
    // fields and attach listeners even though networking and native device
    // integration remain outside the portable runtime.
    const auto installQualifiedBuiltin = [&global, &installBuiltin](const QString &qualified) {
        const auto separator = qualified.lastIndexOf("::");
        const auto shortName = separator >= 0 ? qualified.mid(separator + 2) : qualified;
        if (!global->contains(shortName))
            installBuiltin(shortName);
        global->set(qualified, global->get(shortName));
    };
    for (const auto &name : {QString("flash.events::Event"),
                             QString("flash.events::EventDispatcher"),
                             QString("flash.events::MouseEvent"),
                             QString("flash.events::KeyboardEvent"),
                             QString("flash.events::TimerEvent"),
                             QString("flash.events::StatusEvent"),
                             QString("flash.events::IOErrorEvent"),
                             QString("flash.events::ProgressEvent"),
                             QString("flash.ui::Keyboard"),
                             QString("flash.ui::Mouse"),
                             QString("flash.display::DisplayObject"),
                             QString("flash.display::InteractiveObject"),
                             QString("flash.display::DisplayObjectContainer"),
                             QString("flash.display::Sprite"),
                             QString("flash.display::MovieClip"),
                             QString("flash.display::Shape"),
                             QString("flash.display::Bitmap"),
                             QString("flash.display::SimpleButton"),
                             QString("flash.display::Stage"),
                             QString("flash.text::TextField"),
                             QString("flash.text::TextFormat"),
                             QString("flash.filters::BlurFilter"),
                             QString("flash.filters::GlowFilter"),
                             QString("flash.filters::DropShadowFilter"),
                             QString("flash.media::Sound"),
                             QString("flash.media::SoundChannel"),
                             QString("flash.media::SoundTransform"),
                             QString("flash.media::Video"),
                             QString("flash.net::NetConnection"),
                             QString("flash.net::NetStream"),
                             QString("flash.net::URLStream"),
                             QString("flash.net::URLRequest"),
                             QString("flash.net::URLLoader"),
                             QString("flash.net::URLVariables"),
                             QString("flash.net::SharedObject"),
                             QString("flash.net::LocalConnection"),
                             QString("flash.net::FileReference"),
                             QString("flash.system::ApplicationDomain"),
                             QString("flash.system::Capabilities"),
                             QString("flash.system::Security"),
                             QString("flash.system::System"),
                             QString("flash.display::LoaderContext"),
                             QString("flash.display::StageScaleMode"),
                             QString("flash.display::StageAlign"),
                             QString("flash.geom::Point"),
                             QString("flash.geom::Rectangle"),
                             QString("flash.geom::Matrix"),
                             QString("flash.geom::ColorTransform"),
                             QString("flash.geom::Transform"),
                             QString("flash.display::Loader"),
                             QString("flash.display::BitmapData"),
                             QString("flash.utils::Timer"),
                             QString("flash.utils::ByteArray"),
                             QString("flash.utils::Dictionary")})
        installQualifiedBuiltin(name);

    // SharedObject.getLocal is a static, offline-safe API used by many old
    // games for progress and settings.  Keep the data local to the SWF asset
    // root and return the same lightweight object shape as the constructor
    // path below; network and browser storage integration remain unavailable.
    const auto sharedObjectValue = global->get("SharedObject");
    if (const auto sharedObjectClass = std::get_if<AvmObjectPtr>(&sharedObjectValue);
        sharedObjectClass && *sharedObjectClass && !(*sharedObjectClass)->contains("getLocal")) {
        (*sharedObjectClass)->set("getLocal", std::make_shared<AvmCallable>(
            [this](const std::vector<AvmValue> &) {
                auto instance = std::make_shared<AvmObject>();
                auto data = std::make_shared<AvmObject>();
                const auto statePath = assetRoot.isEmpty()
                                           ? QString()
                                           : QDir(assetRoot).filePath(".native-swf-sharedobject.json");
                if (!statePath.isEmpty()) {
                    QFile state(statePath);
                    if (state.open(QIODevice::ReadOnly)) {
                        QJsonParseError error;
                        const auto document = QJsonDocument::fromJson(state.readAll(), &error);
                        if (error.error == QJsonParseError::NoError && document.isObject())
                            data->restoreSnapshot(document.object());
                    }
                }
                instance->set("data", data);
                instance->set("flush", AvmFunction([data, statePath](const std::vector<double> &) {
                    if (!statePath.isEmpty()) {
                        QSaveFile state(statePath);
                        if (state.open(QIODevice::WriteOnly)) {
                            state.write(QJsonDocument(data->snapshot()).toJson());
                            state.commit();
                        }
                    }
                    return 0.;
                }));
                instance->set("clear", AvmFunction([data, statePath](const std::vector<double> &) {
                    data->clear();
                    if (!statePath.isEmpty())
                        QFile::remove(statePath);
                    return 0.;
                }));
                Logger::global().scoped("avm2.offline").debug("SharedObject.getLocal served local state");
                return AvmValue(instance);
            }));
    }
    const auto videoValue = global->get("Video");
    if (const auto videoClass = std::get_if<AvmObjectPtr>(&videoValue);
        videoClass && *videoClass) {
        (*videoClass)->set("__construct", AvmConstructor([] {
            auto video = std::make_shared<AvmObject>();
            video->set("width", 0.);
            video->set("height", 0.);
            video->set("playing", false);
            video->set("netStream", std::monostate{});
            video->set("attachNetStream", AvmFunction([video](const std::vector<double> &) {
                video->set("netStreamAttached", true);
                return 0.;
            }));
            video->set("clear", AvmFunction([video](const std::vector<double> &) {
                video->set("netStreamAttached", false);
                video->set("playing", false);
                return 0.;
            }));
            return video;
        }));
    }
    const auto streamValue = global->get("NetStream");
    if (const auto streamClass = std::get_if<AvmObjectPtr>(&streamValue);
        streamClass && *streamClass) {
        (*streamClass)->set("__construct", AvmConstructor([] {
            auto stream = std::make_shared<AvmObject>();
            stream->set("playing", false);
            stream->set("closed", false);
            stream->set("position", 0.);
            stream->set("resource", QString());
            stream->set("statusCode", QString());
            stream->set("statusLevel", QString());
            stream->set("play", AvmFunction([stream](const std::vector<double> &v) {
                if (!v.empty()) stream->set("resource", QString::number(v.front(), 'g', 15));
                stream->set("closed", false);
                stream->set("playing", true);
                stream->set("statusCode", QStringLiteral("NetStream.Play.Start"));
                stream->set("statusLevel", QStringLiteral("status"));
                stream->dispatchEvent("status");
                return 0.;
            }));
            stream->set("pause", AvmFunction([stream](const std::vector<double> &) {
                stream->set("playing", false);
                stream->set("statusCode", QStringLiteral("NetStream.Pause.Notify"));
                stream->set("statusLevel", QStringLiteral("status"));
                return 0.;
            }));
            stream->set("resume", AvmFunction([stream](const std::vector<double> &) {
                if (!avmTruthy(stream->get("closed"))) stream->set("playing", true);
                return 0.;
            }));
            stream->set("seek", AvmFunction([stream](const std::vector<double> &v) {
                if (!v.empty()) stream->set("position", std::max(0., v.front()));
                return 0.;
            }));
            stream->set("close", AvmFunction([stream](const std::vector<double> &) {
                stream->set("closed", true);
                stream->set("playing", false);
                stream->set("statusCode", QStringLiteral("NetStream.Play.Stop"));
                stream->set("statusLevel", QStringLiteral("status"));
                return 0.;
            }));
            return stream;
        }));
    }
    const auto urlStreamValue = global->get("URLStream");
    if (const auto urlStreamClass = std::get_if<AvmObjectPtr>(&urlStreamValue);
        urlStreamClass && *urlStreamClass) {
        (*urlStreamClass)->set("__construct", AvmConstructor([this] {
            auto stream = std::make_shared<AvmObject>();
            stream->set("url", QString());
            stream->set("connected", false);
            stream->set("bytesAvailable", 0.);
            stream->set("bytesTotal", 0.);
            stream->set("position", 0.);
            stream->set("data", QString());
            stream->set("statusCode", QString());
            stream->set("statusLevel", QString());
            stream->set("load", AvmFunction([this, stream](const std::vector<double> &) {
                auto path = avmString(stream->get("url"));
                if (path.startsWith("http://") || path.startsWith("https://")) {
                    AssetResolveOptions options;
                    options.allowNetwork = false;
                    options.enforceAssetRoot = true;
                    const auto resolved = AssetResolver::resolve(path, assetRoot, options);
                    if (resolved.ok) {
                        stream->set("data", QString::fromUtf8(resolved.data));
                        stream->set("position", 0.);
                        stream->set("bytesAvailable", double(resolved.data.size()));
                        stream->set("bytesTotal", double(resolved.data.size()));
                        stream->set("connected", true);
                        stream->set("statusCode", QStringLiteral("URLStream.Load.Complete"));
                        stream->set("statusLevel", QStringLiteral("status"));
                        stream->set("source", resolved.source);
                        stream->dispatchEvent("complete");
                        return 0.;
                    }
                    const auto message = resolved.error + QStringLiteral("; attempted ") +
                                         resolved.attempts.join(QStringLiteral(", "));
                    Logger::global().scoped("network").warn(message.toStdString());
                    stream->set("connected", false);
                    stream->set("bytesAvailable", 0.);
                    stream->set("bytesTotal", 0.);
                    stream->set("statusCode", QStringLiteral("URLStream.Load.Failed"));
                    stream->set("statusLevel", QStringLiteral("error"));
                    stream->set("error", message);
                    stream->dispatchEvent("ioError");
                    return 0.;
                }
                if (!QDir::isAbsolutePath(path) && !assetRoot.isEmpty())
                    path = QDir(assetRoot).filePath(path);
                QFile file(path);
                if (!file.open(QIODevice::ReadOnly)) {
                    stream->set("connected", false);
                    stream->set("bytesAvailable", 0.);
                    stream->set("bytesTotal", 0.);
                    stream->set("statusCode", QStringLiteral("URLStream.Load.Failed"));
                    stream->set("statusLevel", QStringLiteral("error"));
                    stream->dispatchEvent("ioError");
                    return 0.;
                }
                const auto bytes = file.readAll();
                stream->set("data", QString::fromUtf8(bytes));
                stream->set("position", 0.);
                stream->set("bytesAvailable", double(bytes.size()));
                stream->set("bytesTotal", double(bytes.size()));
                stream->set("connected", true);
                stream->set("statusCode", QStringLiteral("URLStream.Load.Complete"));
                stream->set("statusLevel", QStringLiteral("status"));
                stream->dispatchEvent("complete");
                return 0.;
            }));
            stream->set("close", AvmFunction([stream](const std::vector<double> &) {
                stream->set("connected", false);
                stream->set("statusCode", QStringLiteral("URLStream.Close"));
                stream->set("statusLevel", QStringLiteral("status"));
                stream->set("bytesAvailable", 0.);
                return 0.;
            }));
            stream->set("readUTFBytes", AvmFunction([stream](const std::vector<double> &v) {
                const auto count = std::max(0., v.empty() ? 0. : v.front());
                const auto data = avmString(stream->get("data"));
                const auto position = std::clamp(int(avmNumber(stream->get("position"))), 0, int(data.size()));
                const auto length = std::min(int(count), int(data.size()) - position);
                stream->set("position", double(position + length));
                stream->set("bytesAvailable", std::max(0., avmNumber(stream->get("bytesAvailable")) - length));
                stream->set("lastRead", data.mid(position, length));
                return 0.;
            }));
            eventTargets.push_back(stream);
            return stream;
        }));
    }
    const auto statusEventValue = global->get("StatusEvent");
    if (const auto statusEventClass = std::get_if<AvmObjectPtr>(&statusEventValue);
        statusEventClass && *statusEventClass) {
        (*statusEventClass)->set("__construct", AvmConstructor([] {
            auto event = std::make_shared<AvmObject>();
            event->set("code", QString());
            event->set("level", QString());
            event->set("status", QString());
            event->set("__statusEvent", true);
            return event;
        }));
    }
    const auto netConnectionValue = global->get("NetConnection");
    if (const auto netConnectionClass = std::get_if<AvmObjectPtr>(&netConnectionValue);
        netConnectionClass && *netConnectionClass) {
        (*netConnectionClass)->set("__construct", AvmConstructor([] {
            auto connection = std::make_shared<AvmObject>();
            connection->set("client", std::make_shared<AvmObject>());
            connection->set("connected", false);
            connection->set("uri", QString());
            connection->set("statusCode", QString());
            connection->set("statusLevel", QString());
            connection->set("connect", AvmFunction([connection](const std::vector<double> &) {
                const auto uri = avmString(connection->get("uri"));
                if (uri.startsWith("http://") || uri.startsWith("https://")) {
                    connection->set("connected", false);
                    connection->set("statusCode", QStringLiteral("NetConnection.Connect.Failed"));
                    connection->set("statusLevel", QStringLiteral("error"));
                    connection->dispatchEvent("netStatus");
                    return 0.;
                }
                connection->set("connected", true);
                connection->set("statusCode", QStringLiteral("NetConnection.Connect.Success"));
                connection->set("statusLevel", QStringLiteral("status"));
                connection->dispatchEvent("netStatus");
                return 0.;
            }));
            connection->set("close", AvmFunction([connection](const std::vector<double> &) {
                connection->set("connected", false);
                connection->set("statusCode", QStringLiteral("NetConnection.Connect.Closed"));
                connection->set("statusLevel", QStringLiteral("status"));
                connection->dispatchEvent("netStatus");
                return 0.;
            }));
            connection->set("call", AvmFunction([](const std::vector<double> &) { return 0.; }));
            return connection;
        }));
    }
    const auto timerClassValue = global->get("Timer");
    if (const auto timerClass = std::get_if<AvmObjectPtr>(&timerClassValue);
        timerClass && *timerClass) {
        (*timerClass)
            ->set("__construct", AvmConstructor([this] {
                      auto timer = std::make_shared<AvmObject>();
                      timer->set("delay", 0.);
                      timer->set("repeatCount", 0.);
                      timer->set("currentCount", 0.);
                      timer->set("running", false);
                      timer->set("start", AvmFunction([this, timer](const std::vector<double> &) {
                                     const auto delay =
                                         std::max(0., avmNumber(timer->get("delay"))) / 1000.;
                                     const auto repeat =
                                         std::max(0., avmNumber(timer->get("repeatCount")));
                                     const auto id =
                                         timers.schedule(delay, repeat == 0., [timer, repeat] {
                                             const auto count =
                                                 avmNumber(timer->get("currentCount")) + 1.;
                                             timer->set("currentCount", count);
                                             timer->dispatchEvent("timer");
                                             if (repeat > 0. && count >= repeat)
                                                 timer->set("running", false);
                                         });
                                     timer->set("timerId", double(id));
                                     timer->set("running", true);
                                     return 0.;
                                 }));
                      timer->set("stop", AvmFunction([this, timer](const std::vector<double> &) {
                                     const auto id = avmNumber(timer->get("timerId"));
                                     if (id > 0)
                                         timers.cancel(TimerScheduler::Id(id));
                                     timer->set("running", false);
                                     return 0.;
                                 }));
                      timer->set("reset", AvmFunction([this, timer](const std::vector<double> &) {
                                     const auto id = avmNumber(timer->get("timerId"));
                                     if (id > 0)
                                         timers.cancel(TimerScheduler::Id(id));
                                     timer->set("currentCount", 0.);
                                     timer->set("running", false);
                                     return 0.;
                                 }));
                      eventTargets.push_back(timer);
                      return timer;
            }));
    }
    const auto byteArrayClassValue = global->get("ByteArray");
    if (const auto byteArrayClass = std::get_if<AvmObjectPtr>(&byteArrayClassValue);
        byteArrayClass && *byteArrayClass) {
        (*byteArrayClass)->set("__construct", AvmConstructor([] {
            auto bytes = std::make_shared<AvmObject>();
            auto data = std::make_shared<std::vector<uint8_t>>();
            bytes->set("position", 0.);
            bytes->set("length", 0.);
            bytes->set("bytesAvailable", 0.);
            bytes->set("writeByte", AvmFunction([bytes, data](const std::vector<double> &values) {
                data->push_back(uint8_t(values.empty() ? 0 : int(values.front())));
                bytes->set("length", double(data->size()));
                bytes->set("bytesAvailable", double(data->size()) - avmNumber(bytes->get("position")));
                return 0.;
            }));
            const auto updateLength = [bytes, data] {
                bytes->set("length", double(data->size()));
                bytes->set("bytesAvailable", double(data->size()) -
                                                   avmNumber(bytes->get("position")));
            };
            bytes->set("writeBoolean", AvmFunction([data, updateLength](const std::vector<double> &v) {
                data->push_back(uint8_t(!v.empty() && v.front() != 0.));
                updateLength();
                return 0.;
            }));
            bytes->set("writeShort", AvmFunction([data, updateLength](const std::vector<double> &v) {
                const auto value = int16_t(v.empty() ? 0 : int(v.front()));
                data->push_back(uint8_t(value));
                data->push_back(uint8_t(value >> 8));
                updateLength();
                return 0.;
            }));
            bytes->set("writeInt", AvmFunction([data, updateLength](const std::vector<double> &v) {
                const auto value = int32_t(v.empty() ? 0 : int(v.front()));
                for (int i = 0; i < 4; ++i)
                    data->push_back(uint8_t(uint32_t(value) >> (8 * i)));
                updateLength();
                return 0.;
            }));
            bytes->set("readUnsignedByte", AvmFunction([bytes, data](const std::vector<double> &) {
                auto position = size_t(std::max(0., avmNumber(bytes->get("position"))));
                if (position >= data->size())
                    return 0.;
                bytes->set("position", double(position + 1));
                bytes->set("bytesAvailable", double(data->size() - position - 1));
                return double((*data)[position]);
            }));
            bytes->set("readBoolean", AvmFunction([bytes, data](const std::vector<double> &) {
                const auto position = size_t(std::max(0., avmNumber(bytes->get("position"))));
                if (position >= data->size()) return 0.;
                bytes->set("position", double(position + 1));
                bytes->set("bytesAvailable", double(data->size() - position - 1));
                return (*data)[position] != 0 ? 1. : 0.;
            }));
            bytes->set("readShort", AvmFunction([bytes, data](const std::vector<double> &) {
                const auto position = size_t(std::max(0., avmNumber(bytes->get("position"))));
                if (position + 2 > data->size()) return 0.;
                const auto value = int16_t(uint16_t((*data)[position]) |
                                           (uint16_t((*data)[position + 1]) << 8));
                bytes->set("position", double(position + 2));
                bytes->set("bytesAvailable", double(data->size() - position - 2));
                return double(value);
            }));
            bytes->set("readInt", AvmFunction([bytes, data](const std::vector<double> &) {
                const auto position = size_t(std::max(0., avmNumber(bytes->get("position"))));
                if (position + 4 > data->size()) return 0.;
                uint32_t value = 0;
                for (int i = 0; i < 4; ++i)
                    value |= uint32_t(uint8_t((*data)[position + i])) << (8 * i);
                bytes->set("position", double(position + 4));
                bytes->set("bytesAvailable", double(data->size() - position - 4));
                return avmInt32Result(value);
            }));
            bytes->set("clear", AvmFunction([bytes, data](const std::vector<double> &) {
                data->clear();
                bytes->set("position", 0.);
                bytes->set("length", 0.);
                bytes->set("bytesAvailable", 0.);
                return 0.;
            }));
            return bytes;
        }));
    }
    const auto dictionaryClassValue = global->get("Dictionary");
    if (const auto dictionaryClass = std::get_if<AvmObjectPtr>(&dictionaryClassValue);
        dictionaryClass && *dictionaryClass) {
        (*dictionaryClass)->set("__construct", AvmConstructor([] {
            auto dictionary = std::make_shared<AvmObject>();
            dictionary->set("weakKeys", false);
            dictionary->set("__dictionary", true);
            dictionary->set("setKey", AvmFunction([dictionary](const std::vector<double> &v) {
                if (v.size() >= 2)
                    dictionary->setDictionaryValue(v[0], v[1]);
                return 0.;
            }));
            dictionary->set("getKey", AvmFunction([dictionary](const std::vector<double> &v) {
                if (v.empty()) return 0.;
                return avmNumber(dictionary->dictionaryValue(v[0]));
            }));
            dictionary->set("removeKey", AvmFunction([dictionary](const std::vector<double> &v) {
                if (!v.empty()) dictionary->removeDictionaryValue(v[0]);
                return 0.;
            }));
            return dictionary;
        }));
    }
    const auto dateClassValue = global->get("Date");
    if (const auto dateClass = std::get_if<AvmObjectPtr>(&dateClassValue); dateClass && *dateClass) {
        (*dateClass)->set("__construct", AvmConstructor([] {
            auto date = std::make_shared<AvmObject>();
            date->set("time", double(QDateTime::currentMSecsSinceEpoch()));
            date->set("getTime", AvmFunction([date](const std::vector<double> &) {
                return avmNumber(date->get("time"));
            }));
            date->set("valueOf", AvmFunction([date](const std::vector<double> &) {
                return avmNumber(date->get("time"));
            }));
            date->set("getFullYear", AvmFunction([date](const std::vector<double> &) {
                return QDateTime::fromMSecsSinceEpoch(qint64(avmNumber(date->get("time"))))
                    .date()
                    .year();
            }));
            date->set("getMonth", AvmFunction([date](const std::vector<double> &) {
                return QDateTime::fromMSecsSinceEpoch(qint64(avmNumber(date->get("time"))))
                           .date()
                           .month() -
                       1;
            }));
            return date;
        }));
    }
    const auto soundClassValue = global->get("Sound");
    if (const auto soundClass = std::get_if<AvmObjectPtr>(&soundClassValue);
        soundClass && *soundClass) {
        (*soundClass)->set("__construct", AvmConstructor([this] {
                               auto sound = std::make_shared<AvmObject>();
                               sound->set("length", 0.);
                               sound->set("bytesLoaded", 0.);
                               sound->set("bytesTotal", 0.);
                               sound->set("isBuffering", false);
                               sound->set("url", QString());
                               sound->set("assetId", 0.);
                               sound->set("format", QString());
                               sound->set(
                                   "play", AvmFunction([this, sound](const std::vector<double> &values) {
                                       const auto assetId = uint16_t(std::max(0., avmNumber(sound->get("assetId"))));
                                       if (soundAssets.contains(assetId)) {
                                           sound->set("bytesLoaded", double(soundAssets.value(assetId)));
                                           sound->set("bytesTotal", double(soundAssets.value(assetId)));
                                           sound->set("length", double(soundAssets.value(assetId)));
                                       }
                                       if (soundFormats.contains(assetId))
                                           sound->set("format", soundFormats.value(assetId));
                                       const auto channel = std::make_shared<AvmObject>();
                                       channel->set("position", 0.);
                                       channel->set("assetLoaded", false);
                                       channel->set("leftPeak", 0.);
                                       channel->set("rightPeak", 0.);
                                       channel->set("stopped", false);
                                       auto soundTransform = std::make_shared<AvmObject>();
                                       soundTransform->set("volume", 1.);
                                       soundTransform->set("pan", 0.);
                                       channel->set("soundTransform", std::move(soundTransform));
                                       channel->set("setSoundTransform", AvmFunction([this, sound, channel](const std::vector<double> &v) {
                                           if (v.size() >= 2) {
                                               auto transform = std::get<AvmObjectPtr>(channel->get("soundTransform"));
                                               transform->set("volume", v[0]);
                                               transform->set("pan", v[1]);
                                               channel->set("leftPeak", std::max(0., v[0] * (1. - std::max(0., v[1]))));
                                               channel->set("rightPeak", std::max(0., v[0] * (1. + std::min(0., v[1]))));
                                               soundEvents.push_back(makeSoundEvent(
                                                   QStringLiteral("transform"),
                                                   uint16_t(std::max(0., avmNumber(sound->get("assetId")))),
                                                   avmNumber(channel->get("position")), v[0], v[1]));
                                           }
                                           return 0.;
                                       }));
                                       channel->set(
                                           "stop",
                                           AvmFunction([this, sound, channel](const std::vector<double> &) {
                                               channel->set("stopped", true);
                                               soundEvents.push_back(makeSoundEvent(
                                                   QStringLiteral("stop"),
                                                   uint16_t(std::max(0., avmNumber(sound->get("assetId")))),
                                                   avmNumber(channel->get("position")), 0., 0.));
                                               return 0.;
                                           }));
                                       eventTargets.push_back(channel);
                                       channel->set("assetLoaded", avmNumber(sound->get("bytesTotal")) > 0. &&
                                                                    isPlayableSoundFormat(avmString(sound->get("format"))));
                                       sound->set("channel", channel);
                                       if (avmTruthy(channel->get("assetLoaded")))
                                           soundEvents.push_back(makeSoundEvent(
                                               QStringLiteral("start"), assetId, 0., 1., 0.));
                                       const auto loops = values.size() > 1
                                                              ? std::max(0, int(values[1]))
                                                              : 0;
                                       timers.schedule(.05 * (loops + 1), false, [this, sound, channel] {
                                           if (!avmTruthy(channel->get("stopped"))) {
                                               channel->set("position", avmNumber(sound->get("length")));
                                               soundEvents.push_back(makeSoundEvent(
                                                   QStringLiteral("stop"),
                                                   uint16_t(std::max(0., avmNumber(sound->get("assetId")))),
                                                   avmNumber(channel->get("position")), 0., 0.));
                                               channel->dispatchEvent("soundComplete");
                                               sound->dispatchEvent("soundComplete");
                                           }
                                       });
                                       return 0.;
                                   }));
                               sound->set("stop", AvmFunction([this, sound](const std::vector<double> &) {
                                              const auto channel = sound->get("channel");
                                              if (const auto object = std::get_if<AvmObjectPtr>(&channel);
                                                  object && *object)
                                                  (*object)->set("stopped", true);
                                              soundEvents.push_back(makeSoundEvent(
                                                  QStringLiteral("stop"),
                                                  uint16_t(std::max(0., avmNumber(sound->get("assetId")))),
                                                  0., 0., 0.));
                                              return 0.;
                                          }));
                               sound->set("close", AvmFunction([](const std::vector<double> &) {
                                              return 0.;
                                          }));
                               return sound;
                           }));
    }
    const auto soundChannelClassValue = global->get("SoundChannel");
    if (const auto soundChannelClass = std::get_if<AvmObjectPtr>(&soundChannelClassValue);
        soundChannelClass && *soundChannelClass) {
        (*soundChannelClass)->set("__construct", AvmConstructor([this] {
            auto channel = std::make_shared<AvmObject>();
            channel->set("position", 0.);
            channel->set("leftPeak", 0.);
            channel->set("rightPeak", 0.);
            channel->set("stopped", false);
            auto soundTransform = std::make_shared<AvmObject>();
            soundTransform->set("volume", 1.);
            soundTransform->set("pan", 0.);
            channel->set("soundTransform", std::move(soundTransform));
            channel->set("setSoundTransform", AvmFunction([channel](const std::vector<double> &v) {
                if (v.size() >= 2) {
                    auto transform = std::get<AvmObjectPtr>(channel->get("soundTransform"));
                    transform->set("volume", v[0]);
                    transform->set("pan", v[1]);
                    channel->set("leftPeak", std::max(0., v[0] * (1. - std::max(0., v[1]))));
                    channel->set("rightPeak", std::max(0., v[0] * (1. + std::min(0., v[1]))));
                }
                return 0.;
            }));
            channel->set("stop", AvmFunction([channel](const std::vector<double> &) {
                channel->set("stopped", true);
                return 0.;
            }));
            eventTargets.push_back(channel);
            return channel;
        }));
    }
    const auto bitmapDataClassValue = global->get("BitmapData");
    if (const auto bitmapDataClass = std::get_if<AvmObjectPtr>(&bitmapDataClassValue);
        bitmapDataClass && *bitmapDataClass) {
        (*bitmapDataClass)->set("__construct", AvmConstructor([] {
            auto bitmap = std::make_shared<AvmObject>();
            auto pixels = std::make_shared<QHash<quint64, uint32_t>>();
            bitmap->set("width", 0.);
            bitmap->set("height", 0.);
            bitmap->set("disposed", false);
            bitmap->set("locked", false);
            bitmap->set("transparent", true);
            bitmap->set("fillColor", 0.);
            bitmap->set("fillRect", AvmFunction([bitmap, pixels](const std::vector<double> &v) {
                if (v.size() < 5)
                    return 0.;
                const auto x = int(v[0]), y = int(v[1]), w = std::max(0, int(v[2])), h = std::max(0, int(v[3]));
                const auto color = uint32_t(v[4]);
                for (int yy = y; yy < y + h; ++yy)
                    for (int xx = x; xx < x + w; ++xx)
                        pixels->insert((quint64(uint32_t(yy)) << 32) | uint32_t(xx), color);
                return 0.;
            }));
            bitmap->set("setPixel32", AvmFunction([pixels](const std::vector<double> &v) {
                if (v.size() >= 3)
                    pixels->insert((quint64(uint32_t(int(v[1]))) << 32) | uint32_t(int(v[0])), uint32_t(v[2]));
                return 0.;
            }));
            bitmap->set("getPixel32", AvmFunction([bitmap, pixels](const std::vector<double> &v) {
                if (v.size() < 2)
                    return 0.;
                const auto key = (quint64(uint32_t(int(v[1]))) << 32) | uint32_t(int(v[0]));
                return double(pixels->value(key, avmToUint32(bitmap->get("fillColor"))));
            }));
            bitmap->set("copyPixels", AvmFunction([pixels](const std::vector<double> &v) {
                // Numeric compatibility form: source pixels are copied from the origin
                // rectangle (x, y, width, height) to (destX, destY).
                if (v.size() < 6)
                    return 0.;
                const int sx = int(v[0]), sy = int(v[1]), w = std::max(0, int(v[2]));
                const int h = std::max(0, int(v[3])), dx = int(v[4]), dy = int(v[5]);
                QHash<quint64, uint32_t> copy;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const auto key = (quint64(uint32_t(sy + y)) << 32) | uint32_t(sx + x);
                        if (pixels->contains(key))
                            copy.insert((quint64(uint32_t(dy + y)) << 32) | uint32_t(dx + x),
                                        pixels->value(key));
                    }
                for (auto it = copy.cbegin(); it != copy.cend(); ++it)
                    pixels->insert(it.key(), it.value());
                return 0.;
            }));
            bitmap->set("draw", AvmFunction([bitmap, pixels](const std::vector<double> &v) {
                if (v.size() >= 5) {
                    const int w = std::max(0, int(v[0])), h = std::max(0, int(v[1]));
                    const auto color = uint32_t(v[2]);
                    const int ox = int(v[3]), oy = int(v[4]);
                    for (int y = 0; y < h; ++y)
                        for (int x = 0; x < w; ++x)
                            pixels->insert((quint64(uint32_t(oy + y)) << 32) | uint32_t(ox + x), color);
                    bitmap->set("lastDrawWidth", double(w));
                    bitmap->set("lastDrawHeight", double(h));
                }
                return 0.;
            }));
            bitmap->set("hitTest", AvmFunction([bitmap](const std::vector<double> &v) {
                if (v.size() < 2 || avmTruthy(bitmap->get("disposed")))
                    return 0.;
                return v[0] >= 0. && v[1] >= 0. && v[0] < avmNumber(bitmap->get("width")) &&
                               v[1] < avmNumber(bitmap->get("height"))
                           ? 1.
                           : 0.;
            }));
            bitmap->set("dispose", AvmFunction([bitmap, pixels](const std::vector<double> &) {
                pixels->clear();
                bitmap->set("disposed", true);
                bitmap->set("width", 0.);
                bitmap->set("height", 0.);
                return 0.;
            }));
            bitmap->set("lock", AvmFunction([bitmap](const std::vector<double> &) {
                bitmap->set("locked", true);
                return 0.;
            }));
            bitmap->set("unlock", AvmFunction([bitmap](const std::vector<double> &) {
                bitmap->set("locked", false);
                return 0.;
            }));
            return bitmap;
        }));
    }
    const auto urlLoaderClassValue = global->get("URLLoader");
    if (const auto urlLoaderClass = std::get_if<AvmObjectPtr>(&urlLoaderClassValue);
        urlLoaderClass && *urlLoaderClass) {
        (*urlLoaderClass)->set("__construct", AvmConstructor([this] {
            auto loader = std::make_shared<AvmObject>();
            loader->set("data", std::monostate{});
            loader->set("bytesLoaded", 0.);
            loader->set("bytesTotal", 0.);
            loader->set("dataFormat", QString("text"));
            loader->set("url", QString());
            loader->set("status", 0.);
            loader->set("requestMethod", QString("GET"));
            loader->set("requestHeaders", std::make_shared<AvmObject>());
            loader->set("connected", false);
            loader->set("close", AvmFunction([loader](const std::vector<double> &) {
                loader->set("connected", false);
                return 0.;
            }));
            loader->set("load", AvmFunction([this, loader](const std::vector<double> &) {
                auto path = avmString(loader->get("url"));
                if (path.startsWith("http://") || path.startsWith("https://")) {
                    AssetResolveOptions options;
                    options.allowNetwork = false;
                    options.enforceAssetRoot = true;
                    const auto resolved = AssetResolver::resolve(path, assetRoot, options);
                    if (resolved.ok) {
                        loader->set("data", QString::fromUtf8(resolved.data));
                        loader->set("bytesLoaded", double(resolved.data.size()));
                        loader->set("bytesTotal", double(resolved.data.size()));
                        loader->set("status", 200.);
                        loader->set("connected", true);
                        loader->set("error", QString());
                        loader->set("source", resolved.source);
                        loader->dispatchEvent("complete");
                        return 0.;
                    }
                    const auto message = resolved.error + QStringLiteral("; attempted ") +
                                         resolved.attempts.join(QStringLiteral(", "));
                    Logger::global().scoped("network").warn(message.toStdString());
                    loader->set("bytesLoaded", 0.);
                    loader->set("bytesTotal", 0.);
                    loader->set("status", 0.);
                    loader->set("connected", false);
                    loader->set("error", message);
                    loader->dispatchEvent("ioError");
                    return 0.;
                }
                if (!QDir::isAbsolutePath(path) && !assetRoot.isEmpty())
                    path = QDir(assetRoot).filePath(path);
                QFile file(path);
                if (file.open(QIODevice::ReadOnly)) {
                    const auto bytes = file.readAll();
                    loader->set("data", QString::fromUtf8(bytes));
                    loader->set("bytesLoaded", double(bytes.size()));
                    loader->set("bytesTotal", double(bytes.size()));
                    loader->set("status", 200.);
                    loader->set("connected", true);
                    loader->set("error", QString());
                    loader->dispatchEvent("complete");
                } else {
                    loader->set("bytesLoaded", 0.);
                    loader->set("bytesTotal", 0.);
                    loader->set("status", 404.);
                    loader->set("connected", false);
                    loader->set("error", QStringLiteral("local resource not found"));
                    loader->dispatchEvent("ioError");
                }
                return 0.;
            }));
            eventTargets.push_back(loader);
            return loader;
        }));
    }
    const auto loaderClassValue = global->get("Loader");
    if (const auto loaderClass = std::get_if<AvmObjectPtr>(&loaderClassValue);
        loaderClass && *loaderClass) {
        (*loaderClass)->set("__construct", AvmConstructor([this] {
            auto loader = std::make_shared<AvmObject>();
            auto info = std::make_shared<AvmObject>();
            info->set("bytesLoaded", 0.);
            info->set("bytesTotal", 0.);
            info->set("content", std::monostate{});
            info->set("url", QString());
            info->set("loaderURL", QString());
            info->set("applicationDomain", std::make_shared<AvmObject>());
            info->set("sharedEvents", false);
            loader->set("content", std::monostate{});
            loader->set("url", QString());
            loader->set("contentLoaderInfo", info);
            loader->set("unload", AvmFunction([this, loader, info](const std::vector<double> &) {
                const auto oldContentValue = loader->get("content");
                const auto oldContent = std::get_if<AvmObjectPtr>(&oldContentValue);
                if (oldContent && *oldContent)
                    eventTargets.erase(std::remove(eventTargets.begin(), eventTargets.end(), *oldContent),
                                       eventTargets.end());
                loader->set("content", std::monostate{});
                info->set("content", std::monostate{});
                nestedMovies.clear();
                nestedMoviePayloads.clear();
                nestedRuntimes.clear();
                nestedFrameTicks.clear();
                return 0.;
            }));
            loader->set("unloadAndStop", AvmFunction([this, loader, info](const std::vector<double> &) {
                const auto oldContentValue = loader->get("content");
                const auto oldContent = std::get_if<AvmObjectPtr>(&oldContentValue);
                if (oldContent && *oldContent)
                    eventTargets.erase(std::remove(eventTargets.begin(), eventTargets.end(), *oldContent),
                                       eventTargets.end());
                loader->set("content", std::monostate{});
                info->set("content", std::monostate{});
                nestedMovies.clear();
                nestedMoviePayloads.clear();
                nestedRuntimes.clear();
                nestedFrameTicks.clear();
                return 0.;
            }));
            loader->set("loadBytes", AvmFunction([loader, info](const std::vector<double> &v) {
                info->set("bytesLoaded", v.empty() ? 0. : v[0]);
                info->set("bytesTotal", info->get("bytesLoaded"));
                auto content = std::make_shared<AvmObject>();
                content->set("loaded", true);
                loader->set("content", content);
                info->set("content", content);
                info->dispatchEvent("complete");
                loader->dispatchEvent("complete");
                return 0.;
            }));
            loader->set("load", AvmFunction([this, loader, info](const std::vector<double> &) {
                auto path = avmString(loader->get("url"));
                AssetResolveOptions options;
                options.allowNetwork = false;
                options.enforceAssetRoot = true;
                const auto resolved = AssetResolver::resolve(path, assetRoot, options);
                if (resolved.ok) {
                    const auto payload = AssetResolver::inspectSwfPayload(resolved.data);
                    if (payload.isSwf && !payload.valid) {
                        const auto error = QStringLiteral("invalid SWF payload: ") + payload.error;
                        info->set("bytesLoaded", 0.);
                        info->set("bytesTotal", 0.);
                        info->set("error", error);
                        info->dispatchEvent("ioError");
                        loader->dispatchEvent("ioError");
                        return 0.;
                    }
                    auto content = std::make_shared<AvmObject>();
                    content->set("url", path);
                    content->set("bytesLoaded", double(resolved.data.size()));
                    content->set("bytesTotal", double(resolved.data.size()));
                    content->set("sourceHash", payload.sourceHash);
                    const auto localRoot = QDir::isAbsolutePath(path)
                                               ? QFileInfo(path).absolutePath()
                                               : assetRoot;
                    content->set("sourceRoot", resolved.source == "local" ? localRoot
                                                                            : resolved.source);
                    content->set("visible", true);
                    content->set("mouseEnabled", true);
                    content->set("x", 0.);
                    content->set("y", 0.);
                    content->set("scaleX", 1.);
                    content->set("scaleY", 1.);
                    content->set("alpha", 1.);
                    content->set("depth", double(nestedMovies.size()));
                    content->set("clipX", 0.);
                    content->set("clipY", 0.);
                    content->set("clipWidth", 0.);
                    content->set("clipHeight", 0.);
                    content->set("contentType", payload.isSwf ? QStringLiteral("application/x-shockwave-flash")
                                                               : QStringLiteral("application/octet-stream"));
                    if (payload.isSwf) {
                        content->set("swfVersion", double(payload.version));
                        content->set("frames", double(payload.frames));
                        content->set("width", payload.width);
                        content->set("height", payload.height);
                        content->set("hitTestPoint", AvmFunction([content](const std::vector<double> &v) {
                            if (v.size() < 2)
                                return 0.;
                            const auto sx = std::clamp(avmNumber(content->get("scaleX")), .01, 16.);
                            const auto sy = std::clamp(avmNumber(content->get("scaleY")), .01, 16.);
                            const auto x = (v[0] - avmNumber(content->get("x"))) / sx;
                            const auto y = (v[1] - avmNumber(content->get("y"))) / sy;
                            return (x >= 0. && y >= 0. && x < avmNumber(content->get("width")) &&
                                    y < avmNumber(content->get("height")))
                                       ? 1.
                                       : 0.;
                        }));
                        try {
                            // Preserve the actual resolved origin so nested relative resources
                            // resolve beside the child SWF rather than beside the parent process.
                            const auto nestedSource = [&]() {
                                if (resolved.source == QStringLiteral("local")) {
                                    return QDir::isAbsolutePath(path)
                                               ? QFileInfo(path).absoluteFilePath()
                                               : QDir(assetRoot).filePath(path);
                                }
                                return path;
                            }();
                            auto nested = Movie::loadBytes(resolved.data, nestedSource);
                            const auto nestedPtr = std::shared_ptr<Movie>(nested.release());
                            nestedMovies.push_back(nestedPtr);
                            nestedMoviePayloads.push_back(resolved.data);
                            QVector<std::shared_ptr<Avm2Interpreter>> childRuntimes;
                            for (const auto &childAbc : nestedPtr->abc) {
                                auto childRuntime = std::make_shared<Avm2Interpreter>(childAbc);
                                childRuntime->setInstructionMetricsEnabled(
                                    instructionMetricsEnabled);
                                if (!childAbc.bodies.empty()) {
                                    try {
                                        childRuntime->run(childAbc.bodies.front(), {}, {}, 100000);
                                    } catch (const std::exception &e) {
                                        Logger::global().scoped("avm2.nested").warn(
                                            "child startup deferred: " + std::string(e.what()));
                                    }
                                }
                                childRuntimes.push_back(std::move(childRuntime));
                            }
                            nestedRuntimes.push_back(std::move(childRuntimes));
                            nestedFrameTicks.push_back(std::numeric_limits<uint64_t>::max());
                            content->set("nestedMovieIndex", double(nestedMovies.size() - 1));
                            content->set("nestedMovieReady", nestedPtr->complete);
                            content->set("nestedSummary", nestedPtr->summary());
                            eventTargets.push_back(content);
                        } catch (const std::exception &e) {
                            info->set("error", QStringLiteral("nested SWF parse failed: ") +
                                           QString::fromUtf8(e.what()));
                            info->dispatchEvent("ioError");
                            loader->dispatchEvent("ioError");
                            return 0.;
                        }
                    }
                    loader->set("content", content);
                    info->set("content", content);
                    info->set("url", path);
                    info->set("bytesLoaded", double(resolved.data.size()));
                    info->set("bytesTotal", double(resolved.data.size()));
                    info->set("source", resolved.source);
                    info->dispatchEvent("complete");
                    loader->dispatchEvent("complete");
                } else {
                    info->set("bytesLoaded", 0.);
                    info->set("bytesTotal", 0.);
                    info->set("error", resolved.error + QStringLiteral("; attempted ") +
                                           resolved.attempts.join(QStringLiteral(", ")));
                    info->dispatchEvent("ioError");
                    loader->dispatchEvent("ioError");
                }
                return 0.;
            }));
            eventTargets.push_back(loader);
            eventTargets.push_back(info);
            return loader;
        }));
    }
    const auto localConnectionClassValue = global->get("LocalConnection");
    if (const auto localConnectionClass = std::get_if<AvmObjectPtr>(&localConnectionClassValue);
        localConnectionClass && *localConnectionClass) {
        (*localConnectionClass)->set("__construct", AvmConstructor([] {
            auto connection = std::make_shared<AvmObject>();
            connection->set("client", std::make_shared<AvmObject>());
            connection->set("connected", false);
            connection->set("connect", AvmFunction([connection](const std::vector<double> &) {
                connection->set("connected", true);
                connection->dispatchEvent("status");
                return 0.;
            }));
            connection->set("close", AvmFunction([connection](const std::vector<double> &) {
                connection->set("connected", false);
                connection->dispatchEvent("status");
                return 0.;
            }));
            connection->set("send", AvmFunction([](const std::vector<double> &) { return 0.; }));
            return connection;
        }));
    }
    if (!global->contains("flash.events::Event"))
        global->set("flash.events::Event", global->get("Event"));
    auto event = std::get<AvmObjectPtr>(global->get("Event"));
    const auto setConstants = [&global](const QString &name,
                                        std::initializer_list<std::pair<QString, QString>> values) {
        const auto value = global->get(name);
        if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object)
            for (const auto &[constant, eventName] : values)
                (*object)->set(constant, eventName);
    };
    setConstants("Event", {{"ENTER_FRAME", "enterFrame"},
                           {"COMPLETE", "complete"},
                           {"CHANGE", "change"},
                           {"ADDED_TO_STAGE", "addedToStage"}});
    setConstants("MouseEvent", {{"CLICK", "click"},
                                {"MOUSE_DOWN", "mouseDown"},
                                {"MOUSE_UP", "mouseUp"},
                                {"MOUSE_MOVE", "mouseMove"},
                                {"ROLL_OVER", "rollOver"},
                                {"ROLL_OUT", "rollOut"}});
    setConstants("KeyboardEvent", {{"KEY_DOWN", "keyDown"}, {"KEY_UP", "keyUp"}});
    setConstants("TimerEvent", {{"TIMER", "timer"}, {"TIMER_COMPLETE", "timerComplete"}});
    setConstants("StatusEvent", {{"STATUS", "status"}});
    setConstants("StageScaleMode", {{"SHOW_ALL", "showAll"}, {"NO_BORDER", "noBorder"},
                                     {"EXACT_FIT", "exactFit"}, {"NO_SCALE", "noScale"}});
    setConstants("StageAlign", {{"TOP", "T"}, {"BOTTOM", "B"}, {"LEFT", "L"},
                                 {"RIGHT", "R"}, {"TOP_LEFT", "TL"}, {"TOP_RIGHT", "TR"},
                                 {"BOTTOM_LEFT", "BL"}, {"BOTTOM_RIGHT", "BR"}});
    const auto keyboardValue = global->get("Keyboard");
    if (const auto keyboard = std::get_if<AvmObjectPtr>(&keyboardValue); keyboard && *keyboard) {
        (*keyboard)->set("LEFT", 37.);
        (*keyboard)->set("UP", 38.);
        (*keyboard)->set("RIGHT", 39.);
        (*keyboard)->set("DOWN", 40.);
        (*keyboard)->set("SPACE", 32.);
        (*keyboard)->set("ENTER", 13.);
        (*keyboard)->set("ESCAPE", 27.);
    }
    const auto mouseValue = global->get("Mouse");
    if (const auto mouse = std::get_if<AvmObjectPtr>(&mouseValue); mouse && *mouse) {
        (*mouse)->set("hide", AvmFunction([](const std::vector<double> &) { return 0.; }));
        (*mouse)->set("show", AvmFunction([](const std::vector<double> &) { return 0.; }));
    }
    installQualifiedBuiltin("flash.events::EventDispatcher");
    auto installDisplayBuiltin = [this, &global, traceTimelineEnabled](const QString &name,
                                                                        bool movieClip) {
        auto klass = std::make_shared<AvmObject>();
        klass->set("__displayBuiltin", true);
        klass->set(
            "__construct", AvmConstructor([this, movieClip, name, traceTimelineEnabled] {
                auto object = std::make_shared<AvmObject>();
                installDisplayListMethods(object);
                object->set("x", 0.);
                object->set("y", 0.);
                object->set("name", QString());
                object->set("scaleX", 1.);
                object->set("scaleY", 1.);
                object->set("rotation", 0.);
                object->set("alpha", 1.);
                object->set("visible", true);
                object->set("mouseEnabled", true);
                object->set("cacheAsBitmap", false);
                object->set("blendMode", QString("normal"));
                object->set("filters", std::make_shared<AvmObject>());
                object->set("filterCount", 0.);
                object->set("applyFilters", AvmFunction([object](const std::vector<double> &v) {
                    object->set("filterCount", v.empty() ? 0. : std::max(0., v[0]));
                    object->set("filtersRendered", true);
                    return 0.;
                }));
                object->set("scale9Grid", std::monostate{});
                object->set("scrollRect", std::monostate{});
                object->set("mask", std::monostate{});
                object->set("opaqueBackground", std::monostate{});
                object->set("cacheAsBitmapMatrix", std::monostate{});
                auto transform = std::make_shared<AvmObject>();
                transform->set("matrix", std::make_shared<AvmObject>());
                transform->set("colorTransform", std::make_shared<AvmObject>());
                object->set("transform", std::move(transform));
                object->set("localToGlobal", AvmFunction([object](const std::vector<double> &v) {
                    if (v.size() >= 2) {
                        const auto sx = avmNumber(object->get("scaleX"));
                        const auto sy = avmNumber(object->get("scaleY"));
                        const auto angle = avmNumber(object->get("rotation")) * 3.141592653589793 / 180.;
                        const auto lx = v[0] * sx, ly = v[1] * sy;
                        object->set("lastGlobalX", lx * std::cos(angle) - ly * std::sin(angle) +
                                                       avmNumber(object->get("x")));
                        object->set("lastGlobalY", lx * std::sin(angle) + ly * std::cos(angle) +
                                                       avmNumber(object->get("y")));
                    }
                    return 0.;
                }));
                object->set("globalToLocal", AvmFunction([object](const std::vector<double> &v) {
                    if (v.size() >= 2) {
                        const auto sx = avmNumber(object->get("scaleX"));
                        const auto sy = avmNumber(object->get("scaleY"));
                        const auto angle = -avmNumber(object->get("rotation")) * 3.141592653589793 / 180.;
                        const auto dx = v[0] - avmNumber(object->get("x"));
                        const auto dy = v[1] - avmNumber(object->get("y"));
                        object->set("lastLocalX", (dx * std::cos(angle) - dy * std::sin(angle)) /
                                                       (sx == 0. ? 1. : sx));
                        object->set("lastLocalY", (dx * std::sin(angle) + dy * std::cos(angle)) /
                                                       (sy == 0. ? 1. : sy));
                    }
                    return 0.;
                }));
                object->set("width", 0.);
                object->set("height", 0.);
                object->set("hitTestPoint", AvmFunction([object](const std::vector<double> &v) {
                                if (v.size() < 2 || !avmTruthy(object->get("visible")))
                                    return 0.;
                                const auto x = avmNumber(object->get("x"));
                                const auto y = avmNumber(object->get("y"));
                                const auto w = std::abs(avmNumber(object->get("width")) *
                                                        avmNumber(object->get("scaleX")));
                                const auto h = std::abs(avmNumber(object->get("height")) *
                                                        avmNumber(object->get("scaleY")));
                                const auto angle = -avmNumber(object->get("rotation")) * 3.141592653589793 / 180.;
                                const auto dx = v[0] - x, dy = v[1] - y;
                                const auto localX = dx * std::cos(angle) - dy * std::sin(angle);
                                const auto localY = dx * std::sin(angle) + dy * std::cos(angle);
                                return (localX >= 0. && localX <= w && localY >= 0. && localY <= h)
                                           ? 1.
                                           : 0.;
                            }));
                object->set("mouseChildren", true);
                object->set("buttonMode", false);
                object->set("useHandCursor", false);
                object->set("hitArea", std::monostate{});
                object->set("tabEnabled", false);
                object->set("focused", false);
                object->set("requestFocus", AvmFunction([object](const std::vector<double> &) {
                    object->set("focused", true);
                    object->dispatchEvent("focus");
                    return 0.;
                }));
                object->set("clearFocus", AvmFunction([object](const std::vector<double> &) {
                    object->set("focused", false);
                    object->dispatchEvent("focusOut");
                    return 0.;
                }));
                object->set("dragging", false);
                object->set("startDrag", AvmFunction([object](const std::vector<double> &) {
                                object->set("dragging", true);
                                return 0.;
                            }));
                object->set("startTouchDrag", AvmFunction([object](const std::vector<double> &) {
                                object->set("dragging", true);
                                return 0.;
                            }));
                object->set("stopDrag", AvmFunction([object](const std::vector<double> &) {
                                object->set("dragging", false);
                                return 0.;
                            }));
                auto graphics = std::make_shared<AvmObject>();
                graphics->set("commandCount", 0.);
                for (const auto &method :
                     {QString("beginFill"), QString("beginBitmapFill"), QString("endFill"),
                      QString("clear"), QString("lineStyle"), QString("moveTo"), QString("lineTo"),
                      QString("drawRect"), QString("drawCircle"), QString("drawRoundRect")})
                    graphics->set(method, AvmFunction([graphics, method](const std::vector<double> &) {
                        graphics->set("commandCount", avmNumber(graphics->get("commandCount")) + 1.);
                        graphics->set("lastCommand", method);
                        return 0.;
                    }));
                object->set("graphics", std::move(graphics));
                object->set("parent", std::monostate{});
                if (stageObject)
                    object->set("stage", stageObject);
                object->set("currentFrame", movieClip ? 1. : 0.);
                object->set("totalFrames", movieClip ? 1. : 0.);
                object->set("playing", movieClip);
                if (!movieClip && name == "Stage") {
                    object->set("stageWidth", 650.);
                    object->set("stageHeight", 550.);
                    object->set("frameRate", 50.);
                    object->set("scaleMode", QString("showAll"));
                    object->set("quality", QString("high"));
                    object->set("displayState", QString("normal"));
                    object->set("invalidate", AvmFunction([](const std::vector<double> &) { return 0.; }));
                }
                object->set(
                    "stop", AvmFunction([object, traceTimelineEnabled](const std::vector<double> &) {
                        if (traceTimelineEnabled)
                            Logger::global().scoped("avm2.timeline").debug(
                                "stop instance=" +
                                std::to_string(avmNumber(object->get("characterId"))) +
                                " name=" + avmString(object->get("name")).toStdString());
                        object->set("playing", false);
                        object->set("__timelineExplicitFrame", true);
                        return 0.;
                    }));
                object->set("play", AvmFunction([object](const std::vector<double> &) {
                                object->set("playing", true);
                                object->set("__timelineExplicitFrame", true);
                                return 0.;
                            }));
                object->set("gotoAndStop",
                            AvmFunction([this, object](const std::vector<double> &v) {
                                if (!v.empty())
                                    object->set("currentFrame", std::max(1., v[0]));
                                if (!v.empty())
                                    object->set("__timelineExplicitFrame", true);
                                if (!v.empty() && isDocumentRoot(globalState, object))
                                    requestedFrame = uint64_t(std::max(1., v[0])) - 1;
                                object->set("playing", false);
                                return 0.;
                            }));
                object->set("gotoAndPlay",
                            AvmFunction([this, object](const std::vector<double> &v) {
                                if (!v.empty())
                                    object->set("currentFrame", std::max(1., v[0]));
                                if (!v.empty())
                                    object->set("__timelineExplicitFrame", true);
                                if (!v.empty() && isDocumentRoot(globalState, object))
                                    requestedFrame = uint64_t(std::max(1., v[0])) - 1;
                                object->set("playing", true);
                                return 0.;
                            }));
                object->set("nextFrame", AvmFunction([object](const std::vector<double> &) {
                                const auto frame = avmNumber(object->get("currentFrame"));
                                const auto total =
                                    std::max(1., avmNumber(object->get("totalFrames")));
                                object->set("currentFrame", std::min(total, frame + 1.));
                                object->set("__timelineExplicitFrame", true);
                                return 0.;
                            }));
                object->set("prevFrame", AvmFunction([object](const std::vector<double> &) {
                                const auto frame = avmNumber(object->get("currentFrame"));
                                object->set("currentFrame", std::max(1., frame - 1.));
                                object->set("__timelineExplicitFrame", true);
                                return 0.;
                            }));
                eventTargets.push_back(object);
                return object;
            }));
        global->set(name, std::move(klass));
    };
    for (const auto &name :
         {QString("DisplayObject"), QString("InteractiveObject"), QString("DisplayObjectContainer"),
          QString("Sprite"), QString("Shape"), QString("Bitmap"), QString("Stage")})
        if (!global->contains(name) ||
            !avmTruthy(std::get<AvmObjectPtr>(global->get(name))->get("__displayBuiltin"))) {
            installDisplayBuiltin(name, false);
            global->set("flash.display::" + name, global->get(name));
        }
    if (!global->contains("MovieClip") ||
        !avmTruthy(std::get<AvmObjectPtr>(global->get("MovieClip"))->get("__displayBuiltin")))
        installDisplayBuiltin("MovieClip", true);
    if (!global->contains("flash.display::MovieClip"))
        global->set("flash.display::MovieClip", global->get("MovieClip"));
    const auto buttonClassValue = global->get("SimpleButton");
    if (const auto buttonClass = std::get_if<AvmObjectPtr>(&buttonClassValue);
        buttonClass && *buttonClass) {
        (*buttonClass)->set("__construct", AvmConstructor([] {
            auto button = std::make_shared<AvmObject>();
            button->set("upState", std::monostate{});
            button->set("overState", std::monostate{});
            button->set("downState", std::monostate{});
            button->set("hitTestState", std::monostate{});
            button->set("enabled", true);
            button->set("useHandCursor", true);
            button->set("trackAsMenu", false);
            button->set("state", QString("up"));
            button->set("focusRect", true);
            button->set("tabEnabled", true);
            button->set("focused", false);
            button->set("requestFocus", AvmFunction([button](const std::vector<double> &) {
                button->set("focused", true);
                button->dispatchEvent("focusIn");
                return 0.;
            }));
            button->set("clearFocus", AvmFunction([button](const std::vector<double> &) {
                button->set("focused", false);
                button->dispatchEvent("focusOut");
                return 0.;
            }));
            button->set("setState", AvmFunction([button](const std::vector<double> &v) {
                const auto previous = avmString(button->get("state"));
                const auto state = v.empty() ? QString("up")
                                             : v[0] <= 0. ? QString("up")
                                                           : v[0] == 1. ? QString("over") : QString("down");
                button->set("state", state);
                if (state != previous) {
                    if (state == "down") button->dispatchEvent("mouseDown");
                    else if (state == "over") button->dispatchEvent("rollOver");
                    else if (previous == "down") button->dispatchEvent("mouseUp");
                    else button->dispatchEvent("rollOut");
                }
                return 0.;
            }));
            button->set("stop", AvmFunction([](const std::vector<double> &) { return 0.; }));
            return button;
        }));
    }
    const auto soundTransformClassValue = global->get("SoundTransform");
    if (const auto soundTransformClass = std::get_if<AvmObjectPtr>(&soundTransformClassValue);
        soundTransformClass && *soundTransformClass) {
        (*soundTransformClass)->set("__construct", AvmConstructor([] {
            auto transform = std::make_shared<AvmObject>();
            transform->set("volume", 1.);
            transform->set("pan", 0.);
            transform->set("leftToLeft", 1.);
            transform->set("leftToRight", 0.);
            transform->set("rightToRight", 1.);
            transform->set("rightToLeft", 0.);
            return transform;
        }));
    }
    const auto installFilter = [&global](const QString &name, AvmConstructor constructor) {
        const auto value = global->get(name);
        if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object)
            (*object)->set("__construct", std::move(constructor));
    };
    installFilter("BlurFilter", AvmConstructor([] {
        auto filter = std::make_shared<AvmObject>();
        filter->set("blurX", 4.);
        filter->set("blurY", 4.);
        filter->set("quality", 1.);
        filter->set("apply", AvmFunction([](const std::vector<double> &) { return 0.; }));
        return filter;
    }));
    installFilter("GlowFilter", AvmConstructor([] {
        auto filter = std::make_shared<AvmObject>();
        filter->set("color", double(0xff0000));
        filter->set("alpha", 1.);
        filter->set("blurX", 6.);
        filter->set("blurY", 6.);
        filter->set("strength", 2.);
        filter->set("quality", 1.);
        filter->set("inner", false);
        filter->set("knockout", false);
        filter->set("apply", AvmFunction([](const std::vector<double> &) { return 0.; }));
        return filter;
    }));
    installFilter("DropShadowFilter", AvmConstructor([] {
        auto filter = std::make_shared<AvmObject>();
        filter->set("distance", 4.);
        filter->set("angle", 45.);
        filter->set("color", double(0));
        filter->set("alpha", 1.);
        filter->set("blurX", 4.);
        filter->set("blurY", 4.);
        filter->set("strength", 1.);
        filter->set("quality", 1.);
        filter->set("inner", false);
        filter->set("knockout", false);
        filter->set("hideObject", false);
        filter->set("apply", AvmFunction([](const std::vector<double> &) { return 0.; }));
        return filter;
    }));
    const auto textFieldClassValue = global->get("TextField");
    if (const auto textFieldClass = std::get_if<AvmObjectPtr>(&textFieldClassValue);
        textFieldClass && *textFieldClass) {
        (*textFieldClass)->set("__construct", AvmConstructor([] {
            auto field = std::make_shared<AvmObject>();
            field->set("text", QString());
            field->set("htmlText", QString());
            field->set("type", QString("dynamic"));
            field->set("restrict", std::monostate{});
            field->set("maxChars", 0.);
            field->set("displayAsPassword", false);
            field->set("rendered", false);
            field->set("render", AvmFunction([field](const std::vector<double> &) {
                field->set("rendered", true);
                field->set("renderedText", field->get("displayText"));
                return 0.;
            }));
            field->set("selectable", true);
            field->set("multiline", false);
            field->set("wordWrap", false);
            field->set("autoSize", QString("none"));
            field->set("textColor", double(0));
            field->set("backgroundColor", double(0xffffff));
            field->set("borderColor", double(0));
            field->set("background", false);
            field->set("border", false);
            field->set("defaultTextFormat", std::make_shared<AvmObject>());
            field->set("textWidth", 0.);
            field->set("textHeight", 0.);
            field->set("selectionBeginIndex", 0.);
            field->set("selectionEndIndex", 0.);
            field->set("alwaysShowSelection", false);
            field->set("focusRect", true);
            field->set("needsSoftKeyboard", false);
            field->set("focused", false);
            field->set("setFocus", AvmFunction([field](const std::vector<double> &) {
                field->set("focused", true);
                field->dispatchEvent("focusIn");
                return 0.;
            }));
            field->set("insertText", AvmFunction([field](const std::vector<double> &v) {
                if (!v.empty()) {
                    auto text = avmString(field->get("text"));
                    text.append(QString::number(v[0], 'g', 15));
                    field->set("text", text);
                }
                return 0.;
            }));
            field->set("setSelection", AvmFunction([field](const std::vector<double> &v) {
                if (!v.empty()) field->set("selectionBeginIndex", std::max(0., v[0]));
                if (v.size() > 1) field->set("selectionEndIndex", std::max(0., v[1]));
                return 0.;
            }));
            field->set("requestSoftKeyboard", AvmFunction([](const std::vector<double> &) { return 0.; }));
            field->set("replaceSelectedText", AvmFunction([field](const std::vector<double> &) {
                field->set("selectionBeginIndex", field->get("selectionEndIndex"));
                return 0.;
            }));
            field->set("getLineIndexAtPoint", AvmFunction([](const std::vector<double> &v) {
                return v.size() > 1 ? std::max(0., std::floor(v[1] / 16.)) : 0.;
            }));
            field->set("getLineLength", AvmFunction([field](const std::vector<double> &) {
                return double(avmString(field->get("text")).size());
            }));
            field->set("appendText", AvmFunction([field](const std::vector<double> &) {
                field->set("text", avmString(field->get("text")));
                return 0.;
            }));
            field->set("setTextFormat", AvmFunction([](const std::vector<double> &) { return 0.; }));
            field->set("getTextFormat", AvmFunction([](const std::vector<double> &) { return 0.; }));
            return field;
        }));
    }
    const auto textFormatClassValue = global->get("TextFormat");
    if (const auto textFormatClass = std::get_if<AvmObjectPtr>(&textFormatClassValue);
        textFormatClass && *textFormatClass) {
        (*textFormatClass)->set("__construct", AvmConstructor([] {
            auto format = std::make_shared<AvmObject>();
            format->set("font", QString());
            format->set("size", 12.);
            format->set("color", 0.);
            format->set("bold", false);
            format->set("italic", false);
            format->set("align", QString("left"));
            format->set("leading", 0.);
            format->set("letterSpacing", 0.);
            format->set("kerning", false);
            format->set("indent", 0.);
            format->set("leftMargin", 0.);
            format->set("rightMargin", 0.);
            return format;
        }));
    }
    if (!global->contains("stage")) {
        auto stage = std::make_shared<AvmObject>();
        stage->set("stageWidth", 650.);
        stage->set("stageHeight", 550.);
        stage->set("frameRate", 50.);
        stage->set("scaleMode", QString("showAll"));
        stage->set("align", QString());
        global->set("stage", std::move(stage));
    }
    if (const auto value = global->get("stage"); std::holds_alternative<AvmObjectPtr>(value))
        stageObject = std::get<AvmObjectPtr>(value);
    if (stageObject) {
        stageObject->set("isStage", true);
        stageObject->setOnStage(true, stageObject);
    }
    if (!global->contains("ExternalInterface")) {
        auto external = std::make_shared<AvmObject>();
        external->set("available", false);
        external->set("call", AvmFunction([](const std::vector<double> &) {
            Logger::global().scoped("avm2.offline").debug(
                "ExternalInterface.call ignored because network/host integration is disabled");
            return 0.;
        }));
        installOfflineServiceMethods(external);
        global->set("ExternalInterface", std::move(external));
    }
    if (!global->contains("Capabilities")) {
        auto capabilities = std::make_shared<AvmObject>();
        capabilities->set("playerType", QString("NativeSwfRunner"));
        capabilities->set("version", QString("10,0,0,0"));
        capabilities->set("language", QString("en"));
        capabilities->set("os", QString("Native"));
        capabilities->set("screenResolutionX", 650.);
        capabilities->set("screenResolutionY", 550.);
        capabilities->set("isDebugger", false);
        capabilities->set("localFileReadDisable", false);
        global->set("Capabilities", std::move(capabilities));
    }
    const auto systemValue = global->get("System");
    if (const auto system = std::get_if<AvmObjectPtr>(&systemValue); system && *system) {
        (*system)->set("totalMemory", 0.);
        (*system)->set("privateMemory", 0.);
        (*system)->set("freeMemory", 0.);
        (*system)->set("gc", AvmFunction([](const std::vector<double> &) { return 0.; }));
        (*system)->set("pause", AvmFunction([](const std::vector<double> &) { return 0.; }));
        (*system)->set("resume", AvmFunction([](const std::vector<double> &) { return 0.; }));
        (*system)->set("setClipboard", AvmFunction([](const std::vector<double> &) { return 0.; }));
    }
    const auto securityValue = global->get("Security");
    if (const auto security = std::get_if<AvmObjectPtr>(&securityValue); security && *security) {
        for (const auto &name : {QString("allowDomain"), QString("allowInsecureDomain"),
                                 QString("loadPolicyFile")})
            (*security)->set(name, AvmFunction([](const std::vector<double> &) { return 0.; }));
    }
    if (!global->contains("navigateToURL"))
        global->set("navigateToURL", AvmFunction([](const std::vector<double> &) { return 0.; }));
    if (!global->contains("sendToURL"))
        global->set("sendToURL", AvmFunction([](const std::vector<double> &) { return 0.; }));
    if (!global->contains("Playtomic")) {
        auto playtomic = std::make_shared<AvmObject>();
        const auto installNoOp = [](const AvmObjectPtr &object, const QString &name) {
            object->set(name, AvmFunction([](const std::vector<double> &) { return 0.; }));
        };
        auto log = std::make_shared<AvmObject>();
        installOfflineServiceMethods(log);
        for (const auto &name : {QString("View"), QString("Play"), QString("LevelStart"),
                                 QString("LevelEnd"), QString("CustomMetric"), QString("Error")})
            installNoOp(log, name);
        playtomic->set("Log", std::move(log));
        auto scores = std::make_shared<AvmObject>();
        for (const auto &name : {QString("Save"), QString("List"), QString("Submit")})
            installNoOp(scores, name);
        playtomic->set("Scores", std::move(scores));
        auto leaderboard = std::make_shared<AvmObject>();
        installNoOp(leaderboard, "Show");
        installNoOp(leaderboard, "Submit");
        playtomic->set("Leaderboard", std::move(leaderboard));
        global->set("Playtomic::Log", playtomic->get("Log"));
        global->set("Playtomic::Scores", playtomic->get("Scores"));
        global->set("Playtomic::Leaderboard", playtomic->get("Leaderboard"));
        global->set("Playtomic", std::move(playtomic));
    }
    auto math = std::make_shared<AvmObject>();
    math->set("abs", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::fabs(v[0]);
              }));
    math->set("floor", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::floor(v[0]);
              }));
    math->set("ceil", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::ceil(v[0]);
              }));
    math->set("round", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::round(v[0]);
              }));
    math->set("sqrt", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::sqrt(v[0]);
              }));
    math->set("sin", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::sin(v[0]);
              }));
    math->set("cos", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::cos(v[0]);
              }));
    math->set("tan", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::tan(v[0]);
              }));
    math->set("exp", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::exp(v[0]);
              }));
    math->set("log", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::log(v[0]);
              }));
    math->set("sign", AvmFunction([](const std::vector<double> &v) {
                  if (v.empty() || std::isnan(v[0]))
                      return std::numeric_limits<double>::quiet_NaN();
                  return v[0] < 0. ? -1. : v[0] > 0. ? 1. : 0.;
              }));
    math->set("atan2", AvmFunction([](const std::vector<double> &v) {
                  return v.size() < 2 ? std::numeric_limits<double>::quiet_NaN()
                                      : std::atan2(v[0], v[1]);
              }));
    math->set("atan", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::atan(v[0]);
              }));
    math->set("asin", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::asin(v[0]);
              }));
    math->set("acos", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::acos(v[0]);
              }));
    math->set("log10", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::quiet_NaN() : std::log10(v[0]);
              }));
    math->set("pow", AvmFunction([](const std::vector<double> &v) {
                  return v.size() < 2 ? std::numeric_limits<double>::quiet_NaN()
                                      : std::pow(v[0], v[1]);
              }));
    math->set("random", AvmFunction([this](const std::vector<double> &) {
                  // Deterministic xorshift stream: replay and save-state
                  // restores produce the same sequence without global RNG
                  // state leaking between SWF sessions.
                  randomState ^= randomState << 7;
                  randomState ^= randomState >> 9;
                  randomState ^= randomState << 8;
                  return double(uint32_t(randomState >> 32)) /
                         double(std::numeric_limits<uint32_t>::max());
              }));
    math->set("PI", 3.14159265358979323846);
    math->set("E", 2.71828182845904523536);
    math->set("max", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? -std::numeric_limits<double>::infinity()
                                   : *std::max_element(v.begin(), v.end());
              }));
    math->set("min", AvmFunction([](const std::vector<double> &v) {
                  return v.empty() ? std::numeric_limits<double>::infinity()
                                   : *std::min_element(v.begin(), v.end());
              }));
    if (initializeRuntime) {
        global->set("Math", std::move(math));
        auto json = std::make_shared<AvmObject>();
        json->set("__json", true);
        global->set("JSON", std::move(json));
        // Many archived games used a site-side purchase gate represented by a
        // global ACTIVATED flag. Preservation runs are offline, so expose the
        // compatibility state as enabled for every movie.
        global->set("ACTIVATED", true);
        global->set("isNaN", AvmFunction([](const std::vector<double> &v) {
            return v.empty() || std::isnan(v.front());
        }));
        global->set("isFinite", AvmFunction([](const std::vector<double> &v) {
            return !v.empty() && std::isfinite(v.front());
        }));
        global->set("int", AvmFunction([](const std::vector<double> &v) {
            if (v.empty() || !std::isfinite(v.front()))
                return 0.;
            return std::trunc(v.front());
        }));
        global->set("uint", AvmFunction([](const std::vector<double> &v) {
            if (v.empty() || !std::isfinite(v.front()))
                return 0.;
            const auto value = std::fmod(std::trunc(v.front()), 4294967296.);
            return value < 0. ? value + 4294967296. : value;
        }));
        global->set("parseInt", std::make_shared<AvmCallable>([](const std::vector<AvmValue> &args) {
            if (args.empty())
                return AvmValue(std::numeric_limits<double>::quiet_NaN());
            auto text = avmString(args.front()).trimmed();
            int radix = args.size() > 1 ? int(avmNumber(args[1])) : 0;
            bool negative = false;
            if (text.startsWith('+') || text.startsWith('-')) {
                negative = text.startsWith('-');
                text.remove(0, 1);
            }
            if (radix == 0)
                radix = text.startsWith("0x", Qt::CaseInsensitive) ? 16 : 10;
            if (radix < 2 || radix > 36)
                return AvmValue(std::numeric_limits<double>::quiet_NaN());
            if (radix == 16 && text.startsWith("0x", Qt::CaseInsensitive))
                text.remove(0, 2);
            qsizetype count = 0;
            while (count < text.size()) {
                const auto digit = text[count].toLatin1();
                const auto value = digit >= '0' && digit <= '9' ? digit - '0'
                                   : digit >= 'a' && digit <= 'z' ? digit - 'a' + 10
                                   : digit >= 'A' && digit <= 'Z' ? digit - 'A' + 10
                                                                  : -1;
                if (value < 0 || value >= radix)
                    break;
                ++count;
            }
            if (!count)
                return AvmValue(std::numeric_limits<double>::quiet_NaN());
            const auto value = text.left(count).toLongLong(nullptr, radix);
            return AvmValue(double(negative ? -value : value));
        }));
        global->set("parseFloat", std::make_shared<AvmCallable>([](const std::vector<AvmValue> &args) {
            if (args.empty())
                return AvmValue(std::numeric_limits<double>::quiet_NaN());
            bool ok = false;
            const auto value = avmString(args.front()).trimmed().toDouble(&ok);
            return AvmValue(ok ? value : std::numeric_limits<double>::quiet_NaN());
        }));
        global->set("trace", AvmFunction([](const std::vector<double> &) { return 0.; }));
        global->set("getTimer", AvmFunction([this](const std::vector<double> &) {
                        return elapsedSeconds * 1000.;
                    }));
        globalState = global;
        installEventDispatcherMethods(globalState);
    }
    if (initializeRuntime && !classInitializersRun) {
        // ABC class initializers establish static fields and registration
        // hooks used by document/frame startup code.  They are load-time
        // actions, so execute them exactly once after the global namespace
        // and builtins are available.  A failing optional initializer should
        // not prevent the rest of the SWF from being probed; the original
        // exception remains visible in the scoped diagnostic log.
        classInitializersRun = true;
        for (const auto &klass : classes) {
            const auto method = klass->metadata().classInitializer;
            auto body = std::find_if(abc.bodies.begin(), abc.bodies.end(),
                                     [method](const Body &candidate) {
                                         return candidate.method == method;
                                     });
            if (body == abc.bodies.end())
                continue;
            AvmObjectPtr classObject;
            const auto classValue = globalState->get(klass->metadata().name);
            if (const auto object = std::get_if<AvmObjectPtr>(&classValue))
                classObject = *object;
            try {
                run(*body, {}, classObject);
            } catch (const std::exception &error) {
                Logger::global().scoped("avm2.bootstrap").debug(
                    "class initializer " + klass->metadata().name.toStdString() + " (" +
                    std::to_string(method) + ") failed: " + error.what());
            }
        }
    }
    uint8_t currentOp = 0;
    bool traceMethodOk = false;
    const auto traceMethodId = NSR_TRACE_VALUE("NSR_TRACE_METHOD").toUInt(&traceMethodOk);
    const auto traceMethodClass = NSR_TRACE_VALUE("NSR_TRACE_METHOD_CLASS");
    const auto traceMethodAbc = NSR_TRACE_VALUE("NSR_TRACE_METHOD_ABC");
    const bool traceProvider = traceProviderEnabled;
    const bool traceScopeObject = traceScopeObjectEnabled;
    const bool traceTimeline = traceTimelineEnabled;
    const bool traceOffline = traceOfflineEnabled;
    const bool traceCalls = traceCallsEnabled;
    const auto &traceProperty = tracePropertyFilter;
    const auto &traceResultProperty = traceResultPropertyFilter;
    const auto receiverClass = receiver && receiver->type()
                                   ? receiver->type()->metadata().name
                                   : QString();
    const bool traceMethod = traceMethodOk && traceMethodId == body.method &&
                             (traceMethodClass.isEmpty() || receiverClass == traceMethodClass) &&
                             (traceMethodAbc.isEmpty() || abc.name == traceMethodAbc);
    auto pop = [&]() {
        if (stack.empty())
            fail(QString("AVM2 operand stack underflow at opcode 0x%1")
                     .arg(currentOp, 2, 16, QChar('0')));
        auto value = std::move(stack.back());
        stack.pop_back();
        return value;
    };
    auto local = [&](uint32_t index) -> AvmValue {
        // A few obfuscated SWFs address activation slots beyond the encoded
        // local_count.  Materialize those slots lazily, while retaining a
        // hard cap so corrupt bytecode cannot allocate unbounded state.
        if (index >= locals.size() && index < 256)
            locals.resize(index + 1);
        if (index >= locals.size())
            fail(QString("AVM2 local register out of bounds (%1/%2)")
                     .arg(index)
                     .arg(locals.size()) + QString(" in method %1 at opcode 0x%2")
                                                   .arg(body.method)
                                                   .arg(currentOp, 2, 16, QChar('0')));
        return locals[index];
    };
    qsizetype pc = 0;
    const auto pushAbcLiteral = [&](const VmInstruction &instruction,
                                    const VmInstructionSpan *decoded) {
        const auto op = instruction.sourceOpcode;
        const auto varOperand = [&](unsigned index, unsigned width = 30) {
            if (decoded) {
                if (index >= decoded->instruction.sourceOperandCount)
                    fail("Missing decoded ABC literal operand");
                if (index + 1 == decoded->instruction.sourceOperandCount)
                    pc = qsizetype(decoded->nextOffset);
                return decoded->instruction.sourceOperands[index];
            }
            VarintReader reader(body.code, pc);
            const auto value = reader.var(width);
            pc += reader.pos;
            return value;
        };
        AvmValue literal;
        if (op == 0x22) {
            varOperand(0);
            literal = 0.; // ABC 46 has no decoded float constant pool
        } else if (op == 0x33 || op == 0x54) {
            varOperand(0);
            literal = 0.; // decimal and float4 pools are not represented here
        } else if (op == 0x24) {
            if (decoded) {
                if (!decoded->instruction.sourceOperandCount)
                    fail("Missing decoded ABC byte literal");
                pc = qsizetype(decoded->nextOffset);
                literal = double(decoded->instruction.sourceOperands[0]);
            } else {
                if (pc >= body.code.size())
                    fail("Truncated pushbyte");
                literal = double(uint8_t(body.code[pc++]));
            }
        } else if (op == 0x25) {
            // ASC-4181 producers encode this as U32 despite the U30
            // operand in the AVM2 reference; Lightspark accepts U32.
            const auto value = varOperand(0, 32);
            literal = double(avmToInt32(double(value)));
        } else if (op >= 0x2c && op <= 0x2f) {
            const auto index = varOperand(0);
            if (op == 0x2c) {
                if (index >= abc.strings.size())
                    fail("Invalid AVM2 string constant");
                literal = abc.strings[index];
            } else if (op == 0x2d) {
                if (index >= abc.ints.size())
                    fail("Invalid AVM2 integer constant");
                literal = double(abc.ints[index]);
            } else if (op == 0x2e) {
                if (index >= abc.uints.size())
                    fail("Invalid AVM2 unsigned integer constant");
                literal = double(abc.uints[index]);
            } else {
                if (index >= abc.doubles.size())
                    fail("Invalid AVM2 double constant");
                literal = abc.doubles[index];
            }
        } else if (op == 0x31) {
            varOperand(0);
            literal = QString(); // namespace pool currently resolves to empty names
        } else if (op == 0x20) {
            literal = nullptr;
        } else if (op == 0x21) {
            literal = std::monostate{};
        } else if (op == 0x26) {
            literal = true;
        } else if (op == 0x27) {
            literal = false;
        } else {
            literal = std::numeric_limits<double>::quiet_NaN();
        }
        if (!executeVmPushLiteral(instruction, stack, std::move(literal)))
            fail("Invalid canonical ABC literal push");
    };
    uint64_t instructions = 0;
    bool recoveredInvalidBranch = false;
    const auto applyBranchTarget = [&](const VmInstruction &instruction,
                                       qsizetype base, int32_t offset,
                                       uint8_t opcode, qsizetype opcodeOffset) {
        if (instruction.branchTarget == VmBranchTarget::Instruction) {
            pc = qsizetype(instruction.branchTargetOffset);
            return;
        }
        if (instruction.branchTarget == VmBranchTarget::End) {
            pc = body.code.size();
            return;
        }
        const auto target = base + offset;
        if (target < 0 || target > body.code.size()) {
            Logger::global().scoped("avm2.branch").warn(
                QString("invalid target %1 after opcode 0x%2 at byte %3 in method %4; terminating method")
                    .arg(target).arg(opcode, 2, 16, QChar('0')).arg(opcodeOffset)
                    .arg(body.method)
                    .toStdString());
            pc = body.code.size();
            recoveredInvalidBranch = true;
            return;
        }
        pc = target;
    };
    const auto dispatchBranch = [&](const VmInstruction &instruction, bool condition,
                                    qsizetype base, int32_t offset, uint8_t opcode,
                                    qsizetype opcodeOffset) {
        return executeVmControlFlow(
            instruction, condition,
            [&](const VmInstruction &lowered) {
                applyBranchTarget(lowered, base, offset, opcode, opcodeOffset);
                return true;
            });
    };
    const auto evaluateUnaryOperation = [this](const VmInstruction &instruction,
                                               AvmValue value) -> AvmValue {
        switch (instruction.sourceOpcode) {
        case 0xb2:
        case 0xe8: {
            bool matches = false;
            if (instruction.immediate < abc.names.size()) {
                const auto typeName = avmPropertyName(abc.names[instruction.immediate]);
                if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object)
                    matches = (*object)->type() && (*object)->type()->inherits(typeName);
            }
            return matches;
        }
        case 0x95: {
            QString type = "undefined";
            if (std::holds_alternative<AvmCallablePtr>(value))
                type = "function";
            else if (std::holds_alternative<std::nullptr_t>(value) ||
                std::holds_alternative<AvmObjectPtr>(value))
                type = "object";
            else if (std::holds_alternative<QString>(value))
                type = "string";
            else if (std::holds_alternative<bool>(value))
                type = "boolean";
            else if (std::holds_alternative<double>(value))
                type = "number";
            return type;
        }
        case 0x73:
        case 0x83:
        case 0xe2: return double(avmToInt32(value));
        case 0x74:
        case 0x88:
        case 0xe3: return double(avmToUint32(value));
        case 0x75:
        case 0x79:
        case 0x7a:
        case 0x84:
        case 0xe4: return avmNumber(value);
        case 0x76:
        case 0x81:
        case 0xe5: return avmTruthy(value);
        case 0x70:
        case 0x71:
        case 0x72:
        case 0x85:
        case 0xdf:
        case 0xe0:
        case 0xe1: return avmString(value);
        case 0x7b: return value;
        case 0x50: return (avmToInt32(value) & 1) ? -1. : 0.;
        case 0x51: {
            const auto byte = uint32_t(avmToInt32(value)) & 0xffu;
            return double(byte < 0x80u ? int32_t(byte) : int32_t(byte) - 0x100);
        }
        case 0x52: {
            const auto word = uint32_t(avmToInt32(value)) & 0xffffu;
            return double(word < 0x8000u ? int32_t(word) : int32_t(word) - 0x10000);
        }
        case 0x8f: return -avmNumber(value);
        case 0x90: return -avmNumber(value);
        case 0x91: return avmNumber(value) + 1.;
        case 0x93: return avmNumber(value) - 1.;
        case 0x96: return !avmTruthy(value);
        case 0x97: return avmInt32Result(~uint32_t(avmToInt32(value)));
        case 0xc0:
            return avmInt32Result(uint32_t(avmToInt32(value)) + 1u);
        case 0xc1:
            return avmInt32Result(uint32_t(avmToInt32(value)) - 1u);
        case 0xc4:
            return avmInt32Result(0u - uint32_t(avmToInt32(value)));
        default:
            fail("Invalid canonical ABC unary operation");
            return std::monostate{};
        }
    };
    const auto evaluateBinaryOperation = [](const VmInstruction &instruction,
                                            AvmValue left,
                                            AvmValue right) -> AvmValue {
        const auto opcode = instruction.sourceOpcode;
        switch (opcode) {
        case 0x1e: {
            const auto index = uint32_t(std::max(0., avmNumber(right)));
            const auto object = std::get_if<AvmObjectPtr>(&left);
            return object && *object ? AvmValue(QString::number(index))
                                     : AvmValue(QString());
        }
        case 0x23: {
            const auto index = uint32_t(std::max(0., avmNumber(right)));
            const auto object = std::get_if<AvmObjectPtr>(&left);
            return object && *object ? (*object)->valueAt(index)
                                     : AvmValue(std::monostate{});
        }
        case 0x98:
            return avmString(left) + avmString(right);
        case 0x9a:
        case 0xa0:
            if (std::holds_alternative<QString>(left) ||
                std::holds_alternative<QString>(right))
                return avmString(left) + avmString(right);
            return avmNumber(left) + avmNumber(right);
        case 0x9b:
        case 0xa1:
            return avmNumber(left) - avmNumber(right);
        case 0x9c:
        case 0xa2:
            return avmNumber(left) * avmNumber(right);
        case 0x9e:
        case 0xc5:
        case 0x9f:
        case 0xc6:
        case 0xc7: {
            const auto lhs = uint32_t(avmToInt32(left));
            const auto rhs = uint32_t(avmToInt32(right));
            uint32_t bits = 0;
            switch (opcode) {
            case 0x9e:
            case 0xc5: bits = lhs + rhs; break;
            case 0x9f:
            case 0xc6: bits = lhs - rhs; break;
            case 0xc7: bits = lhs * rhs; break;
            default: fail("Invalid canonical ABC integer operation");
            }
            return avmInt32Result(bits);
        }
        case 0x9d:
        case 0xa3:
            return avmNumber(left) / avmNumber(right);
        case 0xa4:
            return std::fmod(avmNumber(left), avmNumber(right));
        case 0xa5:
        case 0xa6:
        case 0xa7:
        case 0xa8:
        case 0xa9:
        case 0xaa: {
            const auto signedLhs = avmToInt32(left);
            const auto lhs = uint32_t(signedLhs);
            const auto rhs = avmToUint32(right);
            uint32_t bits = 0;
            switch (opcode) {
            case 0xa5: bits = lhs << (rhs & 31u); break;
            case 0xa6: bits = uint32_t(signedLhs >> (rhs & 31u)); break;
            case 0xa7: bits = lhs >> (rhs & 31u); break;
            case 0xa8: bits = lhs & rhs; break;
            case 0xa9: bits = lhs | rhs; break;
            case 0xaa: bits = lhs ^ rhs; break;
            default: fail("Invalid canonical ABC bitwise operation");
            }
            return avmInt32Result(bits);
        }
        case 0xab:
            return avmAbstractEquals(left, right);
        case 0xac:
            return avmStrictEquals(left, right);
        case 0xb1:
        case 0xb3:
        case 0xe9: {
            bool matches = false;
            if (const auto typeObject = std::get_if<AvmObjectPtr>(&right);
                typeObject && *typeObject) {
                const auto typeName = avmString((*typeObject)->get("name"));
                if (const auto object = std::get_if<AvmObjectPtr>(&left); object && *object)
                    matches = (*object)->type() && (*object)->type()->inherits(typeName);
            }
            return matches;
        }
        case 0x87:
            return std::holds_alternative<std::monostate>(right)
                       ? AvmValue(std::nullptr_t{})
                       : std::move(left);
        case 0xb4:
        case 0xea: {
            const auto name = avmString(left);
            const auto object = std::get_if<AvmObjectPtr>(&right);
            return bool(object && *object &&
                        ((*object)->contains(name) ||
                         (*object)->containsDictionaryValue(left) ||
                         (*object)->containsDictionaryValue(AvmValue(name))));
        }
        case 0xad:
        case 0xae:
        case 0xaf:
        case 0xb0: {
            const auto lhs = avmNumber(left), rhs = avmNumber(right);
            switch (opcode) {
            case 0xad: return lhs < rhs;
            case 0xae: return lhs <= rhs;
            case 0xaf: return lhs > rhs;
            case 0xb0: return lhs >= rhs;
            default: fail("Invalid canonical ABC relational operation");
            }
            return false;
        }
        case 0xb5:
        case 0xb6:
        case 0xb7:
        case 0xb8:
        case 0xb9: {
            const auto lhs = avmNumber(left), rhs = avmNumber(right);
            switch (opcode) {
            case 0xb5: return lhs + rhs;
            case 0xb6: return lhs - rhs;
            case 0xb7: return lhs * rhs;
            case 0xb8: return lhs / rhs;
            case 0xb9: return std::fmod(lhs, rhs);
            default: fail("Invalid canonical ABC number-context operation");
            }
            return std::monostate{};
        }
        default:
            fail("Invalid canonical ABC binary operation");
            return std::monostate{};
        }
    };
    const auto evaluateBinaryExpansion = [](const VmInstruction &, AvmValue objectValue,
                                            AvmValue indexValue) {
        const auto index = uint32_t(std::max(0., avmNumber(indexValue)));
        const auto object = std::get_if<AvmObjectPtr>(&objectValue);
        const auto length = object && *object
                                ? uint32_t(std::max(0., avmNumber((*object)->get("length"))))
                                : 0u;
        const auto hasNext = bool(object && *object && index < length);
        return std::array<AvmValue, 3>{
            std::move(objectValue), double(index + 1), hasNext};
    };
    qsizetype activeInstructionOffset = -1;
    const VmInstructionSpan *activeDecodedInstruction = nullptr;
    const auto writeAbcProperty = [&](AvmValue receiver, uint32_t index,
                                      AvmValue value) {
        const auto object = std::get_if<AvmObjectPtr>(&receiver);
        if (!object || !*object)
            return;
        const auto &rawName = abc.names[index];
        const auto property = rawName.contains("::")
                                  ? rawName.mid(rawName.lastIndexOf("::") + 2)
                                  : rawName;
        if (traceMethod) {
            const auto type = (*object)->type();
            const auto objectValue = std::get_if<AvmObjectPtr>(&value);
            Logger::global().scoped("avm2.trace").debug(
                "method " + std::to_string(body.method) + " write " +
                property.toStdString() + " receiver=" +
                (type ? type->metadata().name.toStdString() : "<none>") +
                " valueKind=" + std::to_string(value.index()) +
                " value=" + avmString(value).toStdString() +
                (objectValue && *objectValue
                     ? " valueMembers=" + (*objectValue)->propertyNames().join(',').toStdString()
                     : std::string()));
        }
        if (traceProperty == property) {
            const auto type = (*object)->type();
            Logger::global().scoped("avm2.property").debug(
                "method " + std::to_string(body.method) + " write=" +
                property.toStdString() + " receiver=" +
                (type ? type->metadata().name.toStdString() : "<none>") +
                " valueKind=" + std::to_string(value.index()) +
                " valueNumber=" + std::to_string(avmNumber(value)));
        }
        if (rawName != property && (*object)->contains(rawName))
            (*object)->set(rawName, value);
        (*object)->set(property, std::move(value));
        if ((property == "text" || property == "htmlText") &&
            (*object)->contains("textWidth")) {
            const auto text = avmString((*object)->get(property));
            (*object)->set("text", text);
            (*object)->set("htmlText", text);
            (*object)->set("textWidth", double(text.size() * 8));
            (*object)->set("textHeight", double(text.count('\n') + 1) * 16.);
        }
    };
    const auto readAbcProperty = [&](AvmValue receiver, uint32_t index) {
        const auto &rawProperty = abc.names[index];
        const auto property = rawProperty.contains("::")
                                  ? rawProperty.mid(rawProperty.lastIndexOf("::") + 2)
                                  : rawProperty;
        if (traceTimeline &&
            (property == "play" || property == "gotoAndPlay" ||
             property == "gotoAndStop")) {
            const auto object = std::get_if<AvmObjectPtr>(&receiver);
            if (object && *object &&
                avmNumber((*object)->get("characterId")) == 1982.)
                Logger::global().scoped("avm2.timeline").debug(
                    "controller call method=" + std::to_string(body.method) +
                    " property=" + property.toStdString() +
                    " frame=" + avmString((*object)->get("currentFrame")).toStdString() +
                    " name=" + avmString((*object)->get("name")).toStdString());
        }
        if (traceMethod)
            Logger::global().scoped("avm2.trace").debug(
                "method " + std::to_string(body.method) + " call " +
                property.toStdString() + " argc=" + std::to_string(args.size()));
        if (property == "addEventListener")
            Logger::global().scoped("avm2.event").debug(
                "encountered addEventListener in method " + std::to_string(body.method));
        if (const auto jsonObject = std::get_if<AvmObjectPtr>(&receiver);
            jsonObject && *jsonObject && avmTruthy((*jsonObject)->get("__json"))) {
            AvmValue result = std::monostate{};
            if (property == "parse" && !args.empty())
                result = avmJsonParse(avmString(args.front()));
            else if (property == "stringify" && !args.empty())
                result = avmJsonStringify(args.front());
            return result;
        }
        if (const auto xmlObject = std::get_if<AvmObjectPtr>(&receiver);
            xmlObject && *xmlObject && (*xmlObject)->contains("__xml")) {
            AvmValue result = std::monostate{};
            const auto xml = avmString((*xmlObject)->get("__xml"));
            if (property == "toString" || property == "toXMLString")
                result = xml;
            else if (property == "hasSimpleContent")
                result = true;
            else if (property == "length")
                result = 1.;
            else if (property == "name") {
                const auto start = xml.indexOf('<') + 1;
                const auto end = xml.indexOf(QRegularExpression("[^A-Za-z0-9_:$-]"), start);
                result = start > 0 ? xml.mid(start, (end > start ? end : xml.size()) - start)
                                   : QString();
            }
            return result;
        }
        if (const auto string = std::get_if<QString>(&receiver)) {
            if (property == "length")
                return AvmValue(double(string->size()));
            return AvmValue(std::monostate{});
        }
        auto object = std::get_if<AvmObjectPtr>(&receiver);
        if (!object || !*object)
            return AvmValue(std::monostate{});
        AvmValue result;
        if (property == "numChildren")
            result = double((*object)->childCount());
        else if (property == "length" && (*object)->contains("length"))
            result = (*object)->get("length");
        else
            result = (*object)->get(property);
        if (traceMethod) {
            const auto type = (*object)->type();
            const auto objectValue = std::get_if<AvmObjectPtr>(&result);
            Logger::global().scoped("avm2.trace").debug(
                "method " + std::to_string(body.method) + " read " +
                property.toStdString() + " receiver=" +
                (type ? type->metadata().name.toStdString() : "<none>") +
                " resultKind=" + std::to_string(result.index()) +
                " result=" + avmString(result).toStdString() +
                (objectValue && *objectValue
                     ? " resultMembers=" + (*objectValue)->propertyNames().join(',').toStdString()
                     : std::string()));
        }
        if (traceProperty == property) {
            const auto type = (*object)->type();
            const auto nested = std::get_if<AvmObjectPtr>(&result);
            Logger::global().scoped("avm2.property").debug(
                "method " + std::to_string(body.method) + " read=" +
                property.toStdString() + " receiver=" +
                (type ? type->metadata().name.toStdString() : "<none>") +
                " receiverId=" +
                std::to_string(avmNumber((*object)->get("characterId"))) +
                " resultKind=" + std::to_string(result.index()) +
                " resultNumber=" + std::to_string(avmNumber(result)) +
                (nested && *nested
                     ? " resultMembers=" + (*nested)->propertyNames().join(',').toStdString()
                     : std::string()));
        }
        return result;
    };
    const auto dispatchCanonicalVmInstruction = [&](const VmInstruction &instruction) {
        return executeVmInstruction(
            instruction, stack,
            [](uint16_t) -> std::optional<AvmValue> { return std::nullopt; },
            [](uint16_t) -> std::optional<AvmValue> { return std::nullopt; },
            [](const VmInstruction &) { return false; },
            [](const VmInstruction &) -> std::optional<bool> { return std::nullopt; },
            [](VmOpcode) {},
            [&](const VmInstruction &valueInstruction) {
                return executeVmBinaryExpansion(
                    valueInstruction, stack, pop, evaluateBinaryExpansion);
            },
            [&](const VmInstruction &frameInstruction) {
                switch (frameInstruction.opcode) {
                case VmOpcode::SetMember:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmMemberOperation(
                        frameInstruction, stack, pop,
                        [](const AvmValue &value) { return avmString(value); },
                        [](AvmValue, const QString &) -> AvmValue {
                            return std::monostate{};
                        },
                        [&](AvmValue receiver, const QString &name, AvmValue value) {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 setpropertylate receiver is not an object");
                            (*object)->set(name, std::move(value));
                        });
                case VmOpcode::DeleteMember:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmDeleteMember(
                        frameInstruction, stack, pop,
                        [](const AvmValue &key) { return avmString(key); },
                        [&](AvmValue receiver, const AvmValue &key,
                            const QString &name) -> AvmValue {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 deletepropertylate receiver is not an object");
                            (*object)->remove(name);
                            (*object)->removeDictionaryValue(key);
                            (*object)->removeDictionaryValue(AvmValue(name));
                            return true;
                        });
                case VmOpcode::DeleteProperty:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmDeleteProperty(
                        frameInstruction, stack, pop,
                        [&](AvmValue receiver, uint32_t index) -> AvmValue {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 deleteproperty receiver is not an object");
                            const auto &rawName = abc.names[index];
                            const auto property = rawName.contains("::")
                                                      ? rawName.mid(rawName.lastIndexOf("::") + 2)
                                                      : rawName;
                            (*object)->remove(property);
                            return true;
                        });
                case VmOpcode::ReadProperty:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmPropertyRead(
                        frameInstruction, stack, pop, readAbcProperty);
                case VmOpcode::ReadNamedProperty:
                case VmOpcode::WriteNamedProperty:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmNamedPropertyOperation(
                        frameInstruction, stack, pop,
                        [&](AvmValue receiver, uint32_t index) -> AvmValue {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail(frameInstruction.sourceOpcode == 0x04
                                         ? "AVM2 getsuper receiver is not an object"
                                         : "AVM2 setsuper receiver is not an object");
                            return (*object)->get(abc.names[index]);
                        },
                        [&](AvmValue receiver, uint32_t index, AvmValue value) {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 setsuper receiver is not an object");
                            (*object)->set(abc.names[index], std::move(value));
                        });
                case VmOpcode::WriteProperty:
                    if (frameInstruction.source != VmSource::Abc)
                        return false;
                    return executeVmPropertyWrite(
                        frameInstruction, stack, pop,
                        [] { return AvmValue(std::monostate{}); },
                        [&] { return AvmValue(scopes.back()); },
                        [&](AvmValue receiver, uint32_t index, AvmValue value) {
                            writeAbcProperty(std::move(receiver), index,
                                             std::move(value));
                        });
                case VmOpcode::ReadSlot:
                case VmOpcode::WriteSlot:
                case VmOpcode::ReadGlobalSlot:
                case VmOpcode::WriteGlobalSlot:
                    return executeVmSlotOperation(
                        frameInstruction, stack, pop,
                        [&](const AvmValue &receiver, uint32_t slot) -> AvmValue {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 getslot receiver is not an object");
                            return (*object)->get("slot" + QString::number(slot));
                        },
                        [&](const AvmValue &receiver, uint32_t slot, AvmValue &&value) {
                            const auto object = std::get_if<AvmObjectPtr>(&receiver);
                            if (!object || !*object)
                                fail("AVM2 setslot receiver is not an object");
                            (*object)->set("slot" + QString::number(slot),
                                           std::move(value));
                        },
                        [&](uint32_t slot) -> AvmValue {
                            return global->get("slot" + QString::number(slot));
                        },
                        [&](uint32_t slot, AvmValue value) {
                            global->set("slot" + QString::number(slot),
                                        std::move(value));
                        });
                case VmOpcode::UpdateLocal: {
                    const auto index = frameInstruction.immediate;
                    if (index < 256 && index >= locals.size())
                        locals.resize(index + 1);
                    if (index >= locals.size())
                        fail(QString("Invalid AVM2 local register (%1/%2)")
                                 .arg(index)
                                 .arg(locals.size()));
                    return executeVmLocalUpdate(
                        frameInstruction,
                        [&](uint32_t localIndex) -> std::optional<AvmValue> {
                            return local(localIndex);
                        },
                        [&](uint32_t localIndex, AvmValue &&updated) {
                            locals[localIndex] = std::move(updated);
                            return true;
                        },
                        [](const AvmValue &value) { return avmNumber(value); },
                        [](double value) { return avmToInt32(value); },
                        [](uint32_t bits) { return avmInt32Result(bits); });
                }
                case VmOpcode::ConstructObject:
                    return executeVmObjectConstruction(
                        frameInstruction, stack, pop,
                        [](const VmInstruction &) {
                            return std::make_shared<AvmObject>();
                        },
                        [](const AvmObjectPtr &object, uint32_t, AvmValue name,
                           AvmValue value) {
                            object->set(avmString(name), std::move(value));
                        },
                        [](AvmObjectPtr object, uint32_t) {
                            return AvmValue(std::move(object));
                        });
                case VmOpcode::ConstructArray:
                    return executeVmArrayConstruction(
                        frameInstruction, stack, pop,
                        [](const VmInstruction &) {
                            return std::make_shared<AvmObject>();
                        },
                        [](const AvmObjectPtr &array, uint32_t index, uint32_t count,
                           AvmValue value) {
                            array->set(QString::number(count - index - 1),
                                       std::move(value));
                        },
                        [](AvmObjectPtr array, uint32_t count) {
                            array->set("length", double(count));
                            return AvmValue(std::move(array));
                        });
                case VmOpcode::PushLiteral:
                    pushAbcLiteral(frameInstruction, activeDecodedInstruction);
                    return true;
                case VmOpcode::PushScope:
                case VmOpcode::PushWith: {
                    auto value = stack.empty() ? AvmValue(std::monostate{}) : pop();
                    auto object = std::get_if<AvmObjectPtr>(&value);
                    if (!object || !*object) {
                        auto boxed = std::make_shared<AvmObject>();
                        boxed->set("value", std::move(value));
                        scopes.push_back(std::move(boxed));
                    } else {
                        scopes.push_back(*object);
                    }
                    return true;
                }
                case VmOpcode::PopScope:
                    if (scopes.size() <= 1)
                        fail("AVM2 scope stack underflow");
                    scopes.pop_back();
                    return true;
                case VmOpcode::LoadScope:
                    return executeVmScopeLoad(
                        frameInstruction, stack,
                        [&](uint32_t index) -> std::optional<AvmValue> {
                            if (index >= scopes.size())
                                fail("AVM2 scope object index out of bounds");
                            return scopes[index];
                        });
                case VmOpcode::LoadGlobalScope:
                    return executeVmScopeLoad(
                        frameInstruction, stack,
                        [&](uint32_t) -> std::optional<AvmValue> { return global; });
                case VmOpcode::ClearLocal:
                case VmOpcode::LoadLocal:
                case VmOpcode::StoreLocal:
                    return executeVmLocalOperation(
                        frameInstruction, stack,
                        [&](uint32_t index) -> std::optional<AvmValue> {
                            return local(index);
                        },
                        [&](uint32_t index, AvmValue &&value) {
                            if (frameInstruction.sourceOpcode == 0x63) {
                                if (index < 256 && index >= locals.size())
                                    locals.resize(index + 1);
                                if (index >= locals.size())
                                    fail(QString("Invalid AVM2 local register (%1/%2)")
                                             .arg(index)
                                             .arg(locals.size()));
                            } else if (!index || index >= uint32_t(locals.size())) {
                                fail(QString("Invalid AVM2 local register (%1/%2)")
                                         .arg(index)
                                         .arg(locals.size()));
                            }
                            locals[index] = std::move(value);
                            return true;
                        },
                        [&](uint32_t index) {
                            if (index < locals.size())
                                locals[index] = std::monostate{};
                            return true;
                        });
                default:
                    return false;
                }
            });
    };
    const auto vmProgram = programFor(body);
    const auto decodedInstructionAt = [&vmProgram](qsizetype offset)
        -> const VmInstructionSpan * {
        if (!vmProgram || !vmProgram->instructionStreamValid || offset < 0 ||
            size_t(offset) >= vmProgram->instructionIndexByOffset.size())
            return nullptr;
        const auto index = vmProgram->instructionIndexByOffset[size_t(offset)];
        if (index == UINT32_MAX || index >= vmProgram->instructions.size())
            return nullptr;
        return &vmProgram->instructions[index];
    };
    // Sequential execution walks this cursor; unresolved branches resync through the byte map.
    size_t decodedInstructionCursor = 0;
    VmInstruction fallbackInstruction;
    const auto readSourceOperand = [&](qsizetype offset, unsigned index,
                                       unsigned width = 30) {
        const auto *decoded = offset == activeInstructionOffset
                                  ? activeDecodedInstruction
                                  : decodedInstructionAt(offset);
        if (decoded) {
            if (index >= decoded->instruction.sourceOperandCount)
                fail("Missing decoded ABC operand");
            if (index + 1 == decoded->instruction.sourceOperandCount)
                pc = qsizetype(decoded->nextOffset);
            return decoded->instruction.sourceOperands[index];
        }
        VarintReader reader(body.code, pc);
        const auto value = reader.var(width);
        pc += reader.pos;
        return value;
    };
    const auto readSourceByte = [&](qsizetype offset, unsigned index) {
        const auto *decoded = offset == activeInstructionOffset
                                  ? activeDecodedInstruction
                                  : decodedInstructionAt(offset);
        if (decoded) {
            if (index >= decoded->instruction.sourceOperandCount)
                fail("Missing decoded ABC byte operand");
            if (index + 1 == decoded->instruction.sourceOperandCount)
                pc = qsizetype(decoded->nextOffset);
            return uint8_t(decoded->instruction.sourceOperands[index]);
        }
        if (pc >= body.code.size())
            fail("Truncated ABC byte operand");
        return uint8_t(body.code[pc++]);
    };
    const auto readSourceS24 = [&](qsizetype offset) {
        const auto *decoded = offset == activeInstructionOffset
                                  ? activeDecodedInstruction
                                  : decodedInstructionAt(offset);
        if (decoded) {
            if (!decoded->instruction.sourceOperandCount)
                fail("Missing decoded ABC branch operand");
            pc = qsizetype(decoded->nextOffset);
            const auto bits = decoded->instruction.sourceOperands[0];
            const auto signedValue = bits < 0x80000000u
                                         ? int64_t(bits)
                                         : int64_t(bits) - int64_t(0x100000000ull);
            return int32_t(signedValue);
        }
        return branchOffset(body.code, pc);
    };
    while (pc < body.code.size()) {
        if (++instructions > instructionBudget)
            fail("AVM2 instruction budget exceeded");
        if (instructionMetricsEnabled)
            ++instructionDispatches;
        const auto instructionStart = pc;
        const VmInstructionSpan *decodedInstruction = nullptr;
        if (vmProgram && vmProgram->instructionStreamValid &&
            decodedInstructionCursor < vmProgram->instructions.size() &&
            vmProgram->instructions[decodedInstructionCursor].instruction.sourceOffset ==
                uint32_t(instructionStart)) {
            decodedInstruction = &vmProgram->instructions[decodedInstructionCursor];
        } else {
            decodedInstruction = decodedInstructionAt(instructionStart);
            if (decodedInstruction && vmProgram)
                decodedInstructionCursor = size_t(
                    decodedInstruction - vmProgram->instructions.data());
        }
        activeInstructionOffset = instructionStart;
        activeDecodedInstruction = decodedInstruction;
        const auto &instructionForDispatch = [&](uint8_t opcode) -> const VmInstruction & {
            if (decodedInstruction)
                return decodedInstruction->instruction;
            fallbackInstruction = lowerAbcInstruction(opcode, uint32_t(instructionStart));
            return fallbackInstruction;
        };
        const auto readBranchOffset = [&](const VmInstruction &instruction) {
            if (!traceMethod && decodedInstruction &&
                (instruction.branchTarget == VmBranchTarget::Instruction ||
                 instruction.branchTarget == VmBranchTarget::End)) {
                pc = qsizetype(decodedInstruction->nextOffset);
                return int32_t(0);
            }
            return readSourceS24(instructionStart);
        };
        const auto op = decodedInstruction
                            ? decodedInstruction->instruction.sourceOpcode
                            : uint8_t(body.code[pc]);
        pc = decodedInstruction ? qsizetype(decodedInstruction->operandOffset) : pc + 1;
        bool pcSetByBranch = false;
        if (hasExecutionStart && !firstOpcodeMs) {
            firstOpcodeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - executionStart)
                                 .count();
            Logger::global().scoped("avm2.timing").info(
                "First opcode lookup: " + std::to_string(*firstOpcodeMs) + " ms");
        }
        currentOp = op;
        if (traceMethod)
            Logger::global().scoped("avm2.trace").debug(
                "abc=" + (abc.name.isEmpty() ? "<unnamed>" : abc.name.toStdString()) +
                " class=" + (receiverClass.isEmpty() ? "<global>" : receiverClass.toStdString()) +
                " method " + std::to_string(body.method) + " pc=" +
                std::to_string(instructionStart) + " opcode=0x" +
                QString::number(op, 16).toStdString() +
                " stack=" + std::to_string(stack.size()) +
                " codeSize=" + std::to_string(body.code.size()) +
                " receiver=" + (receiverClass.isEmpty() ? "<global>"
                                                          : receiverClass.toStdString()));
        try {
            const auto *canonicalInstruction =
                decodedInstruction ? &decodedInstruction->instruction : nullptr;
            const bool canonicalValueInstruction =
                canonicalInstruction &&
                (canonicalInstruction->opcode == VmOpcode::UnaryOperation ||
                 canonicalInstruction->opcode == VmOpcode::BinaryOperation);
            if (canonicalValueInstruction) {
                // The immutable stream already decoded this instruction's operand
                // boundary and canonical operation. Skip the source-opcode switch
                // on the common value-operation path.
                pc = qsizetype(decodedInstruction->nextOffset);
                if (!executeVmValueOperation(*canonicalInstruction, stack, pop,
                                             evaluateUnaryOperation,
                                             evaluateBinaryOperation))
                    fail("ABC value opcode did not execute through the shared VM");
            }
            if (!canonicalValueInstruction) {
                switch (op) {
            case 0x20:
            case 0x21:
            case 0x22:
            case 0x24:
            case 0x25:
            case 0x26:
            case 0x27:
            case 0x28:
            case 0x2c:
            case 0x2d:
            case 0x2e:
            case 0x2f:
            case 0x31:
            case 0x33:
            case 0x34:
            case 0x54: {
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC literal push did not execute through the shared VM");
                break;
            }
            case 0x00: // bkpt (debugger hint)
                break;
            case 0x01: // bkpt: debugger breakpoint marker, no operands
                break;
            case 0x03: { // throw
                const auto value = pop();
                throw AvmThrown(value);
                break;
            }
            case 0x02:
            case 0x09:
                break;
            case 0xef: { // debug: consume debugger metadata without changing runtime state
                readSourceByte(instructionStart, 0); // debug_type
                readSourceOperand(instructionStart, 1);
                readSourceByte(instructionStart, 2); // register
                readSourceOperand(instructionStart, 3);
                break;
            }
            case 0xf0: // debugline: consume source line metadata
            case 0xf1: // debugfile: consume string-pool index
            case 0xf2: { // bkptline: consume source line breakpoint metadata
                readSourceOperand(instructionStart, 0);
                break;
            }
            case 0xf3: // timestamp: debugger timing marker, no runtime stack effect
                break;
            case 0xf5: // undocumented verifypass marker; no stack contract
                Logger::global().scoped("avm2.compat").debug("ignored verifypass opcode 0xf5");
                break;
            case 0x06: { // dxns: set default XML namespace
                readSourceOperand(instructionStart, 0);
                break;
            }
            case 0x07: // dxnslate: set default XML namespace from the stack
                pop();
                break;
            case 0x08: { // kill: clear a local register
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC kill did not execute through the shared VM");
                break;
            }
            case 0x0a: // lf32x4: domain-memory fallback (float4 is not represented yet)
                pop();
                stack.emplace_back(0.);
                break;
            case 0x0b: // sf32x4: discard value and address until float4 memory exists
                pop();
                pop();
                break;
            case 0x35: // li8: domain-memory fallback
                pop();
                stack.emplace_back(0.);
                break;
            case 0x36: // li16: domain-memory fallback
            case 0x37: // li32: domain-memory fallback
            case 0x38: // lf32: domain-memory fallback
            case 0x39: // lf64: domain-memory fallback
                pop();
                stack.emplace_back(0.);
                break;
            case 0x3b: // si16: domain-memory store fallback
                pop();
                pop();
                break;
            case 0x3c: // si32: domain-memory store fallback
                pop();
                pop();
                break;
            case 0x3a: // si8: domain-memory store fallback
                pop();
                pop();
                break;
            case 0x3d: // sf32: domain-memory store fallback
            case 0x3e: // sf64: domain-memory store fallback
                pop();
                pop();
                break;
            case 0x59: { // getdescendants
                const auto index = readSourceOperand(instructionStart, 0);
                const auto receiver = pop();
                const auto result = std::make_shared<AvmObject>();
                const auto wanted = index < abc.names.size() ? avmPropertyName(abc.names[index]) : QString();
                size_t found = 0;
                std::function<void(const AvmObjectPtr &)> visit = [&](const AvmObjectPtr &object) {
                    if (!object)
                        return;
                    for (size_t i = 0; i < object->childCount(); ++i) {
                        const auto child = object->childAt(i);
                        const auto childName = avmString(child->get("name"));
                        if (wanted.isEmpty() || wanted == "*" || wanted == childName)
                            result->set(QString::number(found++), child);
                        visit(child);
                    }
                };
                if (const auto object = std::get_if<AvmObjectPtr>(&receiver))
                    visit(*object);
                result->set("length", double(found));
                stack.emplace_back(result);
                break;
            }
            case 0x5a: { // newcatch: create a bounded catch-scope object
                const auto index = readSourceOperand(instructionStart, 0);
                if (index >= body.handlers.size())
                    fail(QString("AVM2 newcatch index out of bounds (%1/%2")
                             .arg(index)
                             .arg(body.handlers.size()));
                const auto &handler = body.handlers[index];
                auto scope = std::make_shared<AvmObject>();
                scope->set("from", double(handler.from));
                scope->set("to", double(handler.to));
                scope->set("target", double(handler.target));
                if (handler.type < abc.names.size())
                    scope->set("type", avmPropertyName(abc.names[handler.type]));
                if (handler.name < abc.names.size())
                    scope->set("name", avmPropertyName(abc.names[handler.name]));
                stack.emplace_back(scope);
                break;
            }
            case 0x49: { // constructsuper
                const auto count = readSourceOperand(instructionStart, 0);
                auto constructorArgs = popVmArguments(count, pop);
                const auto receiver = pop();
                const auto object = std::get_if<AvmObjectPtr>(&receiver);
                if (!object || !*object)
                    fail("AVM2 constructsuper receiver is not an object");
                const auto type = (*object)->type();
                const auto currentClass = std::find_if(
                    runtimeClasses.cbegin(), runtimeClasses.cend(),
                    [&body](const AvmClassPtr &candidate) {
                        return candidate &&
                               candidate->metadata().instanceInitializer == body.method;
                    });
                const auto owner = currentClass != runtimeClasses.cend() ? *currentClass : type;
                const auto base = owner ? owner->parent() : AvmClassPtr{};
                if (!base)
                    break;
                const auto initializer = base->metadata().instanceInitializer;
                const auto target = std::find_if(
                    abc.bodies.cbegin(), abc.bodies.cend(),
                    [initializer](const Body &candidate) { return candidate.method == initializer; });
                if (target != abc.bodies.cend())
                    run(*target, constructorArgs, *object);
                break;
            }
            case 0x10: { // jump
                const auto &instruction = instructionForDispatch(op);
                const auto branchPc = pc;
                const auto offset = readBranchOffset(instruction);
                if (traceMethod)
                    Logger::global().scoped("avm2.trace").debug(
                        "branch opcodePc=" + std::to_string(instructionStart) +
                        " operandPc=" + std::to_string(branchPc) +
                        " raw=" + body.code.mid(branchPc, 3).toHex().toStdString() +
                        " offset=" + std::to_string(offset) +
                        " base=" + std::to_string(pc));
                if (instruction.opcode != VmOpcode::Jump)
                    fail("ABC branch did not lower to a shared jump operation");
                if (dispatchBranch(instruction, true, pc, offset, op, instructionStart) !=
                    VmControlFlowResult::Taken)
                    fail("ABC jump did not execute as canonical VM control flow");
                if (instruction.branchTarget == VmBranchTarget::Instruction)
                    decodedInstructionCursor = instruction.branchTargetIndex;
                pcSetByBranch = true;
                break;
            }
            case 0x1b: { // lookupswitch
                const auto &instruction = instructionForDispatch(op);
                if (instruction.opcode != VmOpcode::BranchTable)
                    fail("ABC lookupswitch did not lower to a shared branch table");
                uint32_t caseCount = 0;
                qsizetype defaultTarget = 0;
                uint32_t defaultTargetIndex = UINT32_MAX;
                if (decodedInstruction) {
                    const auto &decoded = decodedInstruction->instruction;
                    if (decoded.sourceOperandCount < 2)
                        fail("Missing decoded ABC lookupswitch header");
                    caseCount = decoded.sourceOperands[1];
                    if (decoded.branchTarget == VmBranchTarget::Instruction &&
                        decoded.branchTargetIndex < vmProgram->instructions.size()) {
                        defaultTargetIndex = decoded.branchTargetIndex;
                        defaultTarget = qsizetype(vmProgram->instructions[
                            decoded.branchTargetIndex].instruction.sourceOffset);
                    } else {
                        const auto defaultBits = decoded.sourceOperands[0];
                        const auto defaultOffset = defaultBits < 0x80000000u
                                                       ? int64_t(defaultBits)
                                                       : int64_t(defaultBits) -
                                                             int64_t(0x100000000ull);
                        defaultTarget =
                            qsizetype(int64_t(instructionStart) + defaultOffset);
                    }
                    if (decodedInstruction->branchTableCount != uint64_t(caseCount) + 1 ||
                        decodedInstruction->branchTableOffset >
                            vmProgram->branchTableOffsets.size() ||
                        decodedInstruction->branchTableCount >
                            vmProgram->branchTableOffsets.size() -
                                decodedInstruction->branchTableOffset ||
                        decodedInstruction->branchTableOffset >
                            vmProgram->branchTableTargetIndices.size() ||
                        decodedInstruction->branchTableCount >
                            vmProgram->branchTableTargetIndices.size() -
                                decodedInstruction->branchTableOffset)
                        fail("Invalid decoded ABC lookupswitch table span");
                    pc = qsizetype(decodedInstruction->nextOffset);
                } else {
                    // AVM2 switch offsets are relative to the opcode itself.
                    const auto offset = branchOffset(body.code, pc);
                    defaultTarget = instructionStart + offset;
                    VarintReader countReader(body.code, pc);
                    caseCount = countReader.var();
                    pc += countReader.pos;
                    if (caseCount >= uint64_t(body.code.size() - pc) / 3)
                        fail("Truncated AVM2 lookupswitch table");
                }
                const auto selector = int64_t(avmNumber(pop()));
                const auto selectedEntry = vmBranchTableEntry(
                    instruction, selector, size_t(caseCount));
                if (!selectedEntry)
                    fail("Invalid canonical ABC branch table");
                qsizetype target = defaultTarget;
                uint32_t selectedTargetIndex = *selectedEntry ? UINT32_MAX
                                                               : defaultTargetIndex;
                if (decodedInstruction) {
                    if (*selectedEntry) {
                        const auto tableIndex = decodedInstruction->branchTableOffset +
                                                uint32_t(*selectedEntry - 1);
                        const auto targetIndex =
                            vmProgram->branchTableTargetIndices[tableIndex];
                        if (targetIndex != UINT32_MAX &&
                            targetIndex < vmProgram->instructions.size()) {
                            selectedTargetIndex = targetIndex;
                            target = qsizetype(vmProgram->instructions[targetIndex]
                                                   .instruction.sourceOffset);
                        } else {
                            const auto relative =
                                vmProgram->branchTableOffsets[tableIndex];
                            target = qsizetype(int64_t(instructionStart) + relative);
                        }
                    }
                } else {
                    for (uint32_t n = 0; n <= caseCount; ++n) {
                        const auto relative = branchOffset(body.code, pc);
                        const auto candidate = instructionStart + relative;
                        if (*selectedEntry == size_t(n) + 1)
                            target = candidate;
                    }
                }
                if (target < 0 || target >= body.code.size())
                    fail("AVM2 lookupswitch target out of bounds");
                pc = target;
                if (selectedTargetIndex != UINT32_MAX)
                    decodedInstructionCursor = selectedTargetIndex;
                pcSetByBranch = true;
                break;
            }
            case 0x11:   // iftrue
            case 0x12: { // iffalse
                const auto &instruction = instructionForDispatch(op);
                const auto branchPc = pc;
                const auto offset = readBranchOffset(instruction);
                if (traceMethod)
                    Logger::global().scoped("avm2.trace").debug(
                        "branch opcodePc=" + std::to_string(instructionStart) +
                        " operandPc=" + std::to_string(branchPc) +
                        " raw=" + body.code.mid(branchPc, 3).toHex().toStdString() +
                        " offset=" + std::to_string(offset) +
                        " base=" + std::to_string(pc));
                const auto condition = avmTruthy(pop());
                const auto outcome = dispatchBranch(
                    instruction, condition, pc, offset, op, instructionStart);
                if (outcome == VmControlFlowResult::NotApplicable ||
                    outcome == VmControlFlowResult::Failed)
                    fail("ABC conditional branch did not execute as canonical VM control flow");
                pcSetByBranch = outcome == VmControlFlowResult::Taken;
                if (pcSetByBranch &&
                    instruction.branchTarget == VmBranchTarget::Instruction)
                    decodedInstructionCursor = instruction.branchTargetIndex;
                break;
            }
            case 0x0c:
            case 0x0d:
            case 0x0e:
            case 0x0f:
            case 0x13:
            case 0x14:
            case 0x15:
            case 0x16:
            case 0x17:
            case 0x18:
            case 0x19:
            case 0x1a: {
                const auto &instruction = instructionForDispatch(op);
                if (instruction.opcode != VmOpcode::BranchIf)
                    fail("ABC comparison branch did not lower to a shared conditional branch");
                const auto branchPc = pc;
                const auto offset = readBranchOffset(instruction);
                if (traceMethod)
                    Logger::global().scoped("avm2.trace").debug(
                        "branch opcodePc=" + std::to_string(instructionStart) +
                        " opcode=0x" + QString::number(op, 16).toStdString() +
                        " operandPc=" + std::to_string(branchPc) +
                        " raw=" + body.code.mid(branchPc, 3).toHex().toStdString() +
                        " offset=" + std::to_string(offset) +
                        " base=" + std::to_string(pc));
                const auto take = executeVmBinaryOperation(
                    pop, [&](AvmValue lhs, AvmValue rhs) {
                        bool condition = false;
                        if (op == 0x13)
                            condition = avmAbstractEquals(lhs, rhs);
                        else if (op == 0x14)
                            condition = !avmAbstractEquals(lhs, rhs);
                        else if (op == 0x19)
                            condition = avmStrictEquals(lhs, rhs);
                        else if (op == 0x1a)
                            condition = !avmStrictEquals(lhs, rhs);
                        else {
                            const auto comparison = avmRelationalCompare(lhs, rhs);
                            if (op == 0x0c)
                                condition = !comparison || *comparison >= 0;
                            else if (op == 0x0d)
                                condition = !comparison || *comparison > 0;
                            else if (op == 0x0e)
                                condition = !comparison || *comparison <= 0;
                            else if (op == 0x0f)
                                condition = !comparison || *comparison < 0;
                            else if (op == 0x15)
                                condition = comparison && *comparison < 0;
                            else if (op == 0x16)
                                condition = comparison && *comparison <= 0;
                            else if (op == 0x17)
                                condition = comparison && *comparison > 0;
                            else
                                condition = comparison && *comparison >= 0;
                        }
                        if (traceMethod)
                            Logger::global().scoped("avm2.trace").debug(
                                "branch compare lhsKind=" + std::to_string(lhs.index()) +
                                " lhs=" + avmString(lhs).left(80).toStdString() +
                                " rhsKind=" + std::to_string(rhs.index()) +
                                " rhs=" + avmString(rhs).left(80).toStdString() +
                                " taken=" + std::to_string(condition));
                        return condition;
                    });
                const auto outcome = dispatchBranch(
                    instruction, take, pc, offset, op, instructionStart);
                if (outcome == VmControlFlowResult::NotApplicable ||
                    outcome == VmControlFlowResult::Failed)
                    fail("ABC comparison branch did not execute as canonical VM control flow");
                pcSetByBranch = outcome == VmControlFlowResult::Taken;
                if (pcSetByBranch &&
                    instruction.branchTarget == VmBranchTarget::Instruction)
                    decodedInstructionCursor = instruction.branchTargetIndex;
                break;
            }
            case 0x1c:   // pushwith
            case 0x1d:   // popscope
            case 0x30: { // pushscope
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC scope-stack operation did not execute through the shared VM");
                break;
            }
            case 0x29: // pop
            case 0x2a: // dup
            case 0x2b: { // swap
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("AVM2 stack underflow in shared stack operation");
                break;
            }
            case 0x32: { // hasnext2
                const auto objectIndex = readSourceOperand(instructionStart, 0);
                const auto index = readSourceOperand(instructionStart, 1);
                if (objectIndex >= locals.size() || index >= locals.size())
                    fail("Invalid AVM2 hasnext2 local register");
                const auto object = std::get_if<AvmObjectPtr>(&locals[objectIndex]);
                auto next = uint32_t(std::max(0., avmNumber(locals[index])));
                const auto length =
                    object && *object ? uint32_t(std::max(0., avmNumber((*object)->get("length"))))
                                      : 0u;
                if (next < length) {
                    locals[index] = double(next + 1);
                    stack.emplace_back(true);
                } else {
                    stack.emplace_back(false);
                }
                break;
            }
            case 0x1f: { // hasnext
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC hasnext did not execute through the shared VM");
                break;
            }
            case 0x56: { // newarray
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC newarray did not execute through the shared VM");
                break;
            }
            case 0x57: { // newactivation
                if (body.method >= abc.methods.size() ||
                    !(abc.methods[body.method].flags & 0x02))
                    fail("AVM2 newactivation used without NEED_ACTIVATION method flag");
                auto activation = std::make_shared<AvmObject>();
                for (const auto &trait : body.activationTraits) {
                    if (trait.kind != 0 && trait.kind != 6)
                        fail("AVM2 activation method/accessor traits are unsupported");
                    if (trait.name.isEmpty())
                        fail("AVM2 activation trait has no name");
                    AvmValue value = std::monostate{};
                    if (trait.type && trait.type < abc.names.size()) {
                        auto type = abc.names[trait.type];
                        if (type.contains("::"))
                            type = type.section("::", -1);
                        if (type == "int" || type == "uint")
                            value = 0.;
                        else if (type == "Number")
                            value = std::numeric_limits<double>::quiet_NaN();
                        else if (type == "Boolean")
                            value = false;
                        else
                            value = nullptr;
                    }
                    if (trait.value) {
                        switch (trait.valueKind) {
                        case 0x01:
                            if (trait.value < abc.strings.size())
                                value = abc.strings[trait.value];
                            break;
                        case 0x03:
                            if (trait.value < abc.ints.size())
                                value = double(abc.ints[trait.value]);
                            break;
                        case 0x04:
                            if (trait.value < abc.uints.size())
                                value = double(abc.uints[trait.value]);
                            break;
                        case 0x06:
                            if (trait.value < abc.doubles.size())
                                value = abc.doubles[trait.value];
                            break;
                        case 0x0a:
                            value = false;
                            break;
                        case 0x0b:
                            value = true;
                            break;
                        case 0x0c:
                            value = nullptr;
                            break;
                        default:
                            fail("Unsupported AVM2 activation trait constant kind");
                        }
                    }
                    activation->set(avmPropertyName(trait.name), std::move(value));
                }
                // newactivation produces a value; bytecode decides whether and
                // when to add it to the lexical scope with pushscope.
                stack.emplace_back(std::move(activation));
                break;
            }
            case 0x58: { // newclass
                const auto classIndex = readSourceOperand(instructionStart, 0);
                if (classIndex >= classes.size())
                    fail("Invalid AVM2 class index");
                if (!stack.empty())
                    pop(); // base class is already represented by the runtime class metadata.
                const auto &name = classes[classIndex]->metadata().name;
                stack.push_back(global->get(name));
                break;
            }
            case 0x55: { // newobject
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC newobject did not execute through the shared VM");
                break;
            }
            case 0x04:   // getsuper
            case 0x05: { // setsuper
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (instruction.immediate >= abc.names.size())
                    fail("Invalid AVM2 super property name");
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC super property operation did not execute through the shared VM");
                break;
            }
            case 0x6a: { // deleteproperty
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (instruction.immediate >= abc.names.size())
                    fail("Invalid AVM2 delete property name");
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC property delete did not execute through the shared VM");
                break;
            }
            case 0x6b: { // deletepropertylate
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC dynamic property delete did not execute through the shared VM");
                break;
            }
            case 0x61:   // setproperty
            case 0x68: { // initproperty
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (instruction.immediate >= abc.names.size())
                    fail("Invalid AVM2 property name");
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC property write did not execute through the shared VM");
                break;
            }
            case 0x69: { // setpropertylate
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC dynamic property write did not execute through the shared VM");
                break;
            }
            case 0x6c:   // getslot
            case 0xdb:   // getslot (wide opcode spelling)
            case 0x6d:   // setslot
            case 0xdc:   // setslot (wide opcode spelling)
            case 0x6e:   // getglobalslot
            case 0xdd:   // getglobalslot (wide opcode spelling)
            case 0x6f:   // setglobalslot
            case 0xde: { // setglobalslot (wide opcode spelling)
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC slot operation did not execute through the shared VM");
                break;
            }
            case 0x5f:   // finddef
            case 0x60: { // getlex
                const auto index = readSourceOperand(instructionStart, 0);
                if (index >= abc.names.size())
                    fail("Invalid AVM2 lexical name");
                const auto &name = abc.names[index];
                const auto shortName = avmPropertyName(name);
                AvmValue result = std::monostate{};
                bool found = false;
                int foundScope = -1;
                for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                    if ((*it)->contains(name)) {
                        result = (*it)->get(name);
                        found = true;
                        foundScope = int(std::distance(scopes.begin(), it.base()) - 1);
                        break;
                    }
                    if (shortName != name && (*it)->contains(shortName)) {
                        result = (*it)->get(shortName);
                        found = true;
                        foundScope = int(std::distance(scopes.begin(), it.base()) - 1);
                        break;
                    }
                }
                if (!found && shortName == "undefined") {
                    // `undefined` is an AVM2 builtin value, not an unknown
                    // library name eligible for an offline-service stub.
                    found = true;
                    foundScope = 0;
                }
                if (!found) {
                    // Keep startup resilient when a SWF references a library namespace that
                    // is not implemented yet. A placeholder can still carry later traits.
                    auto placeholder = std::make_shared<AvmObject>();
                    placeholder->set("__offlineService", true);
                    installEventDispatcherMethods(placeholder);
                    installOfflineServiceMethods(placeholder);
                    placeholder->set("__construct", AvmConstructor([] {
                        auto instance = std::make_shared<AvmObject>();
                        instance->set("__offlineService", true);
                        installEventDispatcherMethods(instance);
                        return instance;
                    }));
                    global->set(name, placeholder);
                    if (shortName != name && !global->contains(shortName))
                        global->set(shortName, placeholder);
                    result = placeholder;
                }
                if (traceMethod && (shortName == "_-FK" || shortName == "_-d6"))
                    Logger::global().scoped("avm2.trace").debug(
                        "method " + std::to_string(body.method) + " lexical " +
                        shortName.toStdString() + " found=" + (found ? "1" : "0") +
                        " scope=" + std::to_string(foundScope) +
                        " valueKind=" + std::to_string(result.index()) +
                        " value=" + avmString(result).toStdString());
                if (traceProvider &&
                    isProviderTraceName(name)) {
                    const auto object = std::get_if<AvmObjectPtr>(&result);
                    Logger::global().scoped("avm2.provider").debug(
                        "method " + std::to_string(body.method) + " opcode=0x" +
                        QString::number(op, 16).toStdString() + " lookup=" +
                        name.toStdString() + " found=" + (found ? "1" : "0") +
                        " valueKind=" + std::to_string(result.index()) +
                        ((object && *object)
                             ? " members=" + (*object)->propertyNames().join(',').toStdString() +
                                   " offline=" +
                                   (isOfflineServiceObject(*object) ? "1" : "0")
                             : std::string()));
                }
                stack.push_back(std::move(result));
                break;
            }
            case 0x53: { // applytype
                const auto count = readSourceOperand(instructionStart, 0);
                for (uint32_t i = 0; i < count; ++i)
                    pop();
                const auto base = pop();
                stack.push_back(std::move(base));
                break;
            }
            case 0x65:   // getscopeobject
            case 0x67:   // getouterscope
            case 0xd9: { // producer wide spelling of getouterscope
                const auto &instruction = instructionForDispatch(op);
                const auto operandPc = pc;
                if (!decodedInstruction) {
                    fallbackInstruction.immediate = op == 0x65
                                                        ? readSourceByte(instructionStart, 0)
                                                        : readSourceOperand(instructionStart, 0);
                } else {
                    pc = qsizetype(decodedInstruction->nextOffset);
                }
                if (op == 0x65 && traceScopeObject)
                    Logger::global().scoped("avm2.scope").debug(
                        "method=" + std::to_string(body.method) +
                        " codeSize=" + std::to_string(body.code.size()) +
                        " operandPc=" + std::to_string(operandPc) +
                        " index=" + std::to_string(instruction.immediate) +
                        " nextByte=" +
                        (pc < body.code.size()
                             ? QString::number(uint8_t(body.code[pc]), 16).toStdString()
                             : std::string("<end>")));
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC scope load did not execute through the shared VM");
                break;
            }
            case 0x64: // getglobalscope
            case 0xd8: { // getglobalscope (wide opcode spelling)
                const auto &instruction = instructionForDispatch(op);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC global-scope load did not execute through the shared VM");
                break;
            }
        case 0x5b:   // findpropglobalstrict
        case 0x5c:   // findpropglobal
        case 0x5d:   // findpropstrict
        case 0x5e: { // findproperty
                const auto index = readSourceOperand(instructionStart, 0);
                if (index >= abc.names.size())
                    fail("Invalid AVM2 property name");
                const auto &name = abc.names[index];
                const auto shortName = avmPropertyName(name);
                int foundScope = -1;
                for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                    if ((*it)->contains(name)) {
                        foundScope = int(std::distance(scopes.begin(), it.base()) - 1);
                        stack.emplace_back(*it);
                        goto found_property_scope;
                    } else if (shortName != name && (*it)->contains(shortName)) {
                        foundScope = int(std::distance(scopes.begin(), it.base()) - 1);
                        stack.emplace_back(*it);
                        goto found_property_scope;
                    }
                }
                {
                    auto placeholder = std::make_shared<AvmObject>();
                    placeholder->set("__offlineService", true);
                    installEventDispatcherMethods(placeholder);
                    installOfflineServiceMethods(placeholder);
                    placeholder->set("__construct", AvmConstructor([] {
                        auto instance = std::make_shared<AvmObject>();
                        instance->set("__offlineService", true);
                        installEventDispatcherMethods(instance);
                        return instance;
                    }));
                    global->set(name, placeholder);
                    if (shortName != name && !global->contains(shortName))
                        global->set(shortName, placeholder);
                    // Instance methods often use findpropstrict to obtain the
                    // receiver for a DisplayObjectContainer call, then fetch
                    // the child argument from local0.  If the obfuscated
                    // property is not initialized yet, preserving the
                    // receiver keeps addChild/removeChild on the document
                    // object instead of silently redirecting them to global.
                    if (scopes.size() > 1 && scopes.back()->contains("addChild"))
                        stack.emplace_back(scopes.back());
                    else
                        stack.emplace_back(global);
                }
            found_property_scope:
                if (traceMethod && (shortName == "_-FK" || shortName == "_-d6"))
                    Logger::global().scoped("avm2.trace").debug(
                        "method " + std::to_string(body.method) + " findproperty " +
                        shortName.toStdString() + " scope=" + std::to_string(foundScope));
                break;
            }
            case 0x66: { // getproperty
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (instruction.immediate >= abc.names.size())
                    fail("Invalid AVM2 property name");
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC property read did not execute through the shared VM");
                break;
            }
            case 0x46:   // callproperty
            case 0x4c:   // callproplex (local object stack contract)
            case 0x4f: { // callpropvoid
                const auto index = readSourceOperand(instructionStart, 0);
                const auto count = readSourceOperand(instructionStart, 1);
                if (index >= abc.names.size())
                    fail("Invalid AVM2 call property name");
                auto args = popVmArguments(count, pop);
                auto receiver = pop();
                const auto &rawProperty = abc.names[index];
                const auto property = rawProperty.contains("::")
                                          ? rawProperty.mid(rawProperty.lastIndexOf("::") + 2)
                                          : rawProperty;
                if (traceProvider &&
                    isProviderTraceName(property)) {
                    const auto object = std::get_if<AvmObjectPtr>(&receiver);
                    Logger::global().scoped("avm2.provider").debug(
                        "method " + std::to_string(body.method) + " call=" +
                        rawProperty.toStdString() + " argc=" + std::to_string(args.size()) +
                        " receiverKind=" + std::to_string(receiver.index()) +
                        ((object && *object)
                             ? " members=" + (*object)->propertyNames().join(',').toStdString() +
                                   " offline=" +
                                   (isOfflineServiceObject(*object) ? "1" : "0")
                             : std::string()));
                }
                if (traceOffline) {
                    if (const auto object = std::get_if<AvmObjectPtr>(&receiver);
                        object && *object &&
                        (isOfflineServiceObject(*object) || property == "_-cD")) {
                        QStringList argumentDescriptions;
                        for (const auto &argument : args) {
                            auto description = QString("type=%1 value=%2")
                                                   .arg(argument.index())
                                                   .arg(avmString(argument));
                            if (const auto argumentObject = std::get_if<AvmObjectPtr>(&argument);
                                argumentObject && *argumentObject)
                                description += " members=" +
                                               (*argumentObject)->propertyNames().join(',');
                            argumentDescriptions << description;
                        }
                        Logger::global().scoped("avm2.offline").debug(
                            "offline receiver=" + QString::number(quintptr(object->get()), 16).toStdString() +
                            " method=" + property.toStdString() +
                            " argc=" + std::to_string(args.size()) +
                            " listeners=" + (*object)->eventListenerNames().join(',').toStdString() +
                            " members=" + (*object)->propertyNames().join(',').toStdString() +
                            " args=" + argumentDescriptions.join(" | ").toStdString());
                    }
                }
                if (traceMethod)
                    Logger::global().scoped("avm2.trace").debug(
                        "method " + std::to_string(body.method) + " invoke " +
                        property.toStdString() + " argc=" + std::to_string(args.size()));
                if (traceMethod &&
                    (property == "_-Ym" || property == "_-FB" || property == "_-GL" ||
                     property == "_-FN" || property == "_-fJ")) {
                    const auto object = std::get_if<AvmObjectPtr>(&receiver);
                    const auto member = object && *object ? (*object)->get(property) : AvmValue{};
                    const auto memberObject = std::get_if<AvmObjectPtr>(&member);
                    const auto kind = std::holds_alternative<std::monostate>(member) ? "undefined"
                                      : std::holds_alternative<AvmObjectPtr>(member) ? "object"
                                      : std::holds_alternative<AvmCallablePtr>(member) ? "callable"
                                      : std::holds_alternative<AvmFunction>(member) ? "function"
                                      : std::holds_alternative<AvmConstructor>(member) ? "constructor"
                                                                                       : "other";
                    Logger::global().scoped("avm2.trace").debug(
                        "method " + std::to_string(body.method) + " member " +
                        property.toStdString() + " kind=" + kind +
                        (object && *object
                             ? " receiverClass=" + ((*object)->type()
                                                        ? (*object)->type()->metadata().name.toStdString()
                                                        : std::string("<none>"))
                             : std::string()) +
                        (memberObject && *memberObject
                             ? " members=" + (*memberObject)->propertyNames().join(',').toStdString() +
                                   " offline=" + (isOfflineServiceObject(*memberObject) ? "1" : "0")
                             : " value=" + avmString(member).toStdString()));
                }
                if (const auto string = std::get_if<QString>(&receiver)) {
                    AvmValue result = std::monostate{};
                    if (property == "toUpperCase")
                        result = string->toUpper();
                    else if (property == "toLowerCase")
                        result = string->toLower();
                    else if (property == "toString")
                        result = *string;
                    else if (property == "trim")
                        result = string->trimmed();
                    else if (property == "localeCompare" && !args.empty())
                        result = double(QString::compare(*string, avmString(args[0]), Qt::CaseSensitive));
                    else if (property == "charAt" && !args.empty())
                        result = string->mid(int(avmNumber(args[0])), 1);
                    else if (property == "charCodeAt" && !args.empty()) {
                        const auto position = int(avmNumber(args[0]));
                        result = position >= 0 && position < string->size()
                                     ? AvmValue(double(string->at(position).unicode()))
                                     : AvmValue(std::numeric_limits<double>::quiet_NaN());
                    } else if (property == "indexOf" && !args.empty())
                        result = double(string->indexOf(avmString(args[0])));
                    else if (property == "lastIndexOf" && !args.empty())
                        result = double(string->lastIndexOf(avmString(args[0])));
                    else if (property == "startsWith" && !args.empty())
                        result = string->startsWith(avmString(args[0]));
                    else if (property == "endsWith" && !args.empty())
                        result = string->endsWith(avmString(args[0]));
                    else if (property == "concat") {
                        auto combined = *string;
                        for (const auto &argument : args)
                            combined += avmString(argument);
                        result = std::move(combined);
                    } else if (property == "slice") {
                        const auto length = int(string->size());
                        auto start = args.empty() ? 0 : int(avmNumber(args[0]));
                        auto end = args.size() > 1 ? int(avmNumber(args[1])) : length;
                        start = start < 0 ? std::max(0, length + start) : std::min(length, start);
                        end = end < 0 ? std::max(0, length + end) : std::min(length, end);
                        result = start < end ? string->mid(start, end - start) : QString();
                    }
                    else if (property == "split") {
                        const auto separator = args.empty() ? QString() : avmString(args[0]);
                        const auto parts =
                            separator.isEmpty() ? QStringList{*string} : string->split(separator);
                        auto array = std::make_shared<AvmObject>();
                        for (int i = 0; i < parts.size(); ++i)
                            array->set(QString::number(i), parts[i]);
                        array->set("length", double(parts.size()));
                        result = std::move(array);
                    } else if (property == "replace" && args.size() >= 2)
                        result = string->replace(avmString(args[0]), avmString(args[1]));
                    else if ((property == "substr" || property == "substring") && !args.empty()) {
                        const auto start = std::max(0, int(avmNumber(args[0])));
                        const auto length = args.size() > 1 ? std::max(0, int(avmNumber(args[1])))
                                                            : string->size() - start;
                        result = string->mid(start, property == "substr" ? length : length);
                    }
                    if (!std::holds_alternative<std::monostate>(result)) {
                        if (op == 0x46 || op == 0x4c)
                            stack.push_back(std::move(result));
                        break;
                    }
                }
                if (const auto number = std::get_if<double>(&receiver)) {
                    if (property == "toString") {
                        if (op == 0x46 || op == 0x4c)
                            stack.emplace_back(QString::number(*number, 'g', 15));
                        break;
                    }
                    if (property == "toFixed") {
                        const auto digits =
                            args.empty() ? 0 : std::clamp(int(avmNumber(args[0])), 0, 20);
                        if (op == 0x46 || op == 0x4c)
                            stack.emplace_back(QString::number(*number, 'f', digits));
                        break;
                    }
                }
                auto object = std::get_if<AvmObjectPtr>(&receiver);
                if (!object || !*object)
                    break;
                if ((*object)->contains("__statusEvent")) {
                    if (property == "clone") {
                        auto copy = std::make_shared<AvmObject>();
                        copy->set("type", (*object)->get("type"));
                        copy->set("code", (*object)->get("code"));
                        copy->set("level", (*object)->get("level"));
                        copy->set("status", (*object)->get("status"));
                        copy->set("__statusEvent", true);
                        if (op == 0x46 || op == 0x4c)
                            stack.emplace_back(std::move(copy));
                        break;
                    }
                    if (property == "toString") {
                        if (op == 0x46 || op == 0x4c)
                            stack.emplace_back(avmString((*object)->get("type")) + " " +
                                               avmString((*object)->get("code")) + " " +
                                               avmString((*object)->get("level")));
                        break;
                    }
                }
                if ((*object)->contains("__urlVariables") && property == "toString") {
                    QStringList fields;
                    for (const auto &name : (*object)->propertyNames()) {
                        if (name == "__urlVariables" || name == "toString")
                            continue;
                        fields.push_back(QUrl::toPercentEncoding(name) + "=" +
                                         QUrl::toPercentEncoding(avmString((*object)->get(name))));
                    }
                    std::sort(fields.begin(), fields.end());
                    if (op == 0x46 || op == 0x4c)
                        stack.emplace_back(fields.join('&'));
                    break;
                }
                AvmValue result = std::monostate{};
                if (property == "hasOwnProperty" && !args.empty()) {
                    result = (*object)->contains(avmString(args[0]));
                } else if (property == "propertyIsEnumerable" && !args.empty()) {
                    result = (*object)->contains(avmString(args[0]));
            } else if (property == "toString") {
                result = QString("[object Object]");
            } else if (property == "containsPoint" && args.size() >= 2 &&
                       (*object)->contains("width") && (*object)->contains("height")) {
                const auto x = avmNumber((*object)->get("x"));
                const auto y = avmNumber((*object)->get("y"));
                const auto w = avmNumber((*object)->get("width"));
                const auto h = avmNumber((*object)->get("height"));
                result = avmNumber(args[0]) >= x && avmNumber(args[0]) <= x + w &&
                         avmNumber(args[1]) >= y && avmNumber(args[1]) <= y + h;
            } else if (property == "contains" && args.size() >= 2 &&
                       (*object)->contains("width") && (*object)->contains("height")) {
                const auto x = avmNumber((*object)->get("x"));
                const auto y = avmNumber((*object)->get("y"));
                const auto w = avmNumber((*object)->get("width"));
                const auto h = avmNumber((*object)->get("height"));
                result = avmNumber(args[0]) >= x && avmNumber(args[0]) <= x + w &&
                         avmNumber(args[1]) >= y && avmNumber(args[1]) <= y + h;
            } else if (property == "offset" && args.size() >= 2 && (*object)->contains("x")) {
                (*object)->set("x", avmNumber((*object)->get("x")) + avmNumber(args[0]));
                (*object)->set("y", avmNumber((*object)->get("y")) + avmNumber(args[1]));
            } else if (property == "setTo" && args.size() >= 2 && (*object)->contains("x")) {
                (*object)->set("x", args[0]);
                (*object)->set("y", args[1]);
            } else if (property == "clone" && (*object)->contains("x")) {
                auto clone = std::make_shared<AvmObject>();
                for (const auto &key : {QString("x"), QString("y"), QString("width"), QString("height")})
                    if ((*object)->contains(key))
                        clone->set(key, (*object)->get(key));
                result = std::move(clone);
                } else if (property == "concat") {
                    // Array.concat creates a shallow copy and expands array
                    // arguments one level, preserving object-valued entries.
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    auto concatenated = std::make_shared<AvmObject>();
                    size_t output = 0;
                    for (size_t i = 0; i < length; ++i)
                        concatenated->set(QString::number(output++),
                                         (*object)->get(QString::number(i)));
                    for (const auto &argument : args) {
                        if (std::holds_alternative<AvmObjectPtr>(argument)) {
                            const auto nested = std::get<AvmObjectPtr>(argument);
                            const auto nestedLength = nested
                                                          ? size_t(std::max(0., avmNumber(nested->get("length"))))
                                                          : 0;
                            if (nested && nested->contains("length")) {
                                for (size_t i = 0; i < nestedLength; ++i)
                                    concatenated->set(QString::number(output++),
                                                     nested->get(QString::number(i)));
                                continue;
                            }
                        }
                        concatenated->set(QString::number(output++), argument);
                    }
                    concatenated->set("length", double(output));
                    result = std::move(concatenated);
                } else if (property == "push") {
                    auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    for (const auto &argument : args)
                        (*object)->set(QString::number(length++), argument);
                    (*object)->set("length", double(length));
                    result = double(length);
                } else if (property == "pop") {
                    auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    if (length) {
                        const auto key = QString::number(length - 1);
                        result = (*object)->get(key);
                        (*object)->remove(key);
                        (*object)->set("length", double(length - 1));
                    } else
                        result = std::monostate{};
                } else if (property == "shift") {
                    auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    if (length) {
                        result = (*object)->get("0");
                        for (size_t i = 1; i < length; ++i)
                            (*object)->set(QString::number(i - 1),
                                           (*object)->get(QString::number(i)));
                        (*object)->remove(QString::number(length - 1));
                        (*object)->set("length", double(length - 1));
                    }
                } else if (property == "unshift") {
                    auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    for (size_t i = length; i > 0; --i)
                        (*object)->set(QString::number(i + args.size() - 1),
                                       (*object)->get(QString::number(i - 1)));
                    for (size_t i = 0; i < args.size(); ++i)
                        (*object)->set(QString::number(i), args[i]);
                    length += args.size();
                    (*object)->set("length", double(length));
                    result = double(length);
                } else if (property == "insertAt" && args.size() >= 2) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    const auto requested = avmNumber(args[0]);
                    if ((*object)->contains("__vector") &&
                        (!std::isfinite(requested) || requested < 0. || requested > length ||
                         std::floor(requested) != requested))
                        fail("Vector insertAt index out of range");
                    const auto position = std::min(length, size_t(std::max(0., requested)));
                    for (size_t i = length; i > position; --i)
                        (*object)->set(QString::number(i), (*object)->get(QString::number(i - 1)));
                    (*object)->set(QString::number(position), args[1]);
                    (*object)->set("length", double(length + 1));
                } else if (property == "removeAt" && !args.empty()) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    const auto requested = avmNumber(args[0]);
                    if ((*object)->contains("__vector") &&
                        (!std::isfinite(requested) || requested < 0. || requested >= length ||
                         std::floor(requested) != requested))
                        fail("Vector removeAt index out of range");
                    const auto position = size_t(std::max(0., requested));
                    if (position < length) {
                        result = (*object)->get(QString::number(position));
                        for (size_t i = position + 1; i < length; ++i)
                            (*object)->set(QString::number(i - 1),
                                           (*object)->get(QString::number(i)));
                        (*object)->remove(QString::number(length - 1));
                        (*object)->set("length", double(length - 1));
                    }
                } else if ((property == "reduce" || property == "reduceRight") && !args.empty()) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    if (!length && args.size() < 2)
                        fail("Array reduce of empty array with no initial value");
                    const bool reverse = property == "reduceRight";
                    size_t cursor = reverse ? length : 0;
                    AvmValue accumulator;
                    if (args.size() > 1)
                        accumulator = args[1];
                    else {
                        cursor = reverse ? length - 1 : 1;
                        accumulator = (*object)->get(QString::number(reverse ? length - 1 : 0));
                    }
                    while (reverse ? cursor > 0 : cursor < length) {
                        const auto index = reverse ? cursor - 1 : cursor++;
                        const auto value = (*object)->get(QString::number(index));
                        accumulator = invokeAvmCall(args[0],
                                                    {accumulator, value, double(index), AvmValue(*object)});
                        if (reverse)
                            cursor = index;
                    }
                    result = std::move(accumulator);
                } else if (property == "indexOf" && !args.empty()) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    result = -1.;
                    for (size_t i = 0; i < length; ++i)
                        if (avmString((*object)->get(QString::number(i))) == avmString(args[0])) {
                            result = double(i);
                            break;
                        }
                } else if (property == "lastIndexOf" && !args.empty()) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    result = -1.;
                    for (size_t i = length; i > 0; --i)
                        if (avmString((*object)->get(QString::number(i - 1))) == avmString(args[0])) {
                            result = double(i - 1);
                            break;
                        }
                } else if ((property == "forEach" || property == "map" ||
                            property == "filter" || property == "some" ||
                            property == "every") && !args.empty()) {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    auto mapped = std::make_shared<AvmObject>();
                    bool predicate = property == "every";
                    size_t output = 0;
                    for (size_t i = 0; i < length; ++i) {
                        const auto value = (*object)->get(QString::number(i));
                        const auto callbackResult = invokeAvmCall(
                            args[0], {value, double(i), AvmValue(*object)});
                        if (property == "map")
                            mapped->set(QString::number(output++), callbackResult);
                        else if (property == "filter" && avmTruthy(callbackResult))
                            mapped->set(QString::number(output++), value);
                        else if (property == "some" && avmTruthy(callbackResult)) {
                            predicate = true;
                            break;
                        } else if (property == "every" && !avmTruthy(callbackResult)) {
                            predicate = false;
                            break;
                        }
                    }
                    if (property == "map" || property == "filter") {
                        mapped->set("length", double(output));
                        result = std::move(mapped);
                    } else if (property == "some" || property == "every")
                        result = predicate;
                } else if (property == "join") {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    const auto separator = args.empty() ? QString(",") : avmString(args[0]);
                    QStringList values;
                    for (size_t i = 0; i < length; ++i)
                        values << avmString((*object)->get(QString::number(i)));
                    result = values.join(separator);
                } else if (property == "slice") {
                    const auto length = int(std::max(0., avmNumber((*object)->get("length"))));
                    auto start = args.empty() ? 0 : int(avmNumber(args[0]));
                    auto end = args.size() > 1 ? int(avmNumber(args[1])) : length;
                    start = start < 0 ? std::max(0, length + start) : std::min(length, start);
                    end = end < 0 ? std::max(0, length + end) : std::min(length, end);
                    auto sliced = std::make_shared<AvmObject>();
                    int output = 0;
                    for (int i = start; i < end; ++i)
                        sliced->set(QString::number(output++), (*object)->get(QString::number(i)));
                    sliced->set("length", double(output));
                    result = std::move(sliced);
                } else if (property == "splice" && !args.empty()) {
                    const auto length = int(std::max(0., avmNumber((*object)->get("length"))));
                    auto start = int(avmNumber(args[0]));
                    start = start < 0 ? std::max(0, length + start) : std::min(length, start);
                    const auto removeCount =
                        args.size() > 1 ? std::clamp(int(avmNumber(args[1])), 0, length - start)
                                        : length - start;
                    auto removed = std::make_shared<AvmObject>();
                    for (int i = 0; i < removeCount; ++i)
                        removed->set(QString::number(i),
                                     (*object)->get(QString::number(start + i)));
                    removed->set("length", double(removeCount));
                    const auto insertCount = int(args.size()) - 2;
                    for (int i = start + removeCount; i < length; ++i)
                        (*object)->set(QString::number(i - removeCount + insertCount),
                                       (*object)->get(QString::number(i)));
                    for (int i = 0; i < insertCount; ++i)
                        (*object)->set(QString::number(start + i), args[size_t(i + 2)]);
                    for (int i = length - removeCount + insertCount; i < length; ++i)
                        (*object)->remove(QString::number(i));
                    (*object)->set("length", double(length - removeCount + insertCount));
                    result = std::move(removed);
                } else if (property == "reverse") {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    for (size_t i = 0; i < length / 2; ++i) {
                        const auto left = (*object)->get(QString::number(i));
                        const auto right = (*object)->get(QString::number(length - i - 1));
                        (*object)->set(QString::number(i), right);
                        (*object)->set(QString::number(length - i - 1), left);
                    }
                    result = *object;
                } else if (property == "sort") {
                    const auto length = size_t(std::max(0., avmNumber((*object)->get("length"))));
                    std::vector<AvmValue> values;
                    values.reserve(length);
                    for (size_t i = 0; i < length; ++i)
                        values.push_back((*object)->get(QString::number(i)));
                    std::sort(values.begin(), values.end(),
                              [](const AvmValue &lhs, const AvmValue &rhs) {
                                  return avmString(lhs) < avmString(rhs);
                              });
                    for (size_t i = 0; i < values.size(); ++i)
                        (*object)->set(QString::number(i), values[i]);
                    result = *object;
                } else if (property == "concat") {
                    auto combined = std::make_shared<AvmObject>();
                    size_t output = 0;
                    const auto append = [&combined, &output](const AvmValue &value) {
                        const auto array = std::get_if<AvmObjectPtr>(&value);
                        if (array && *array && (*array)->contains("length")) {
                            const auto length =
                                size_t(std::max(0., avmNumber((*array)->get("length"))));
                            for (size_t i = 0; i < length; ++i)
                                combined->set(QString::number(output++),
                                              (*array)->get(QString::number(i)));
                        } else {
                            combined->set(QString::number(output++), value);
                        }
                    };
                    append(*object);
                    for (const auto &argument : args)
                        append(argument);
                    combined->set("length", double(output));
                    result = std::move(combined);
                } else if (property == "addChild" && !args.empty()) {
                    if (const auto child = std::get_if<AvmObjectPtr>(&args[0])) {
                        const bool offlineService = isOfflineServiceObject(*child);
                        if (!offlineService && *child)
                            (*child)->set("__runtimeCreatedDisplayObject", true);
                        result = offlineService ? AvmValue(*child) : AvmValue((*object)->addChild(*child));
                        if (traceMethod)
                            Logger::global().scoped("avm2.trace").debug(
                                "addChild parentId=" + std::to_string(avmNumber((*object)->get("characterId"))) +
                                " parentName=" + avmString((*object)->get("name")).toStdString() +
                                " parentClass=" + ((*object)->type()
                                    ? (*object)->type()->metadata().name.toStdString() : std::string("<none>")) +
                                " childId=" + ((*child) ? std::to_string(avmNumber((*child)->get("characterId")))
                                                          : std::string("<null>")) +
                                " childName=" + ((*child) ? avmString((*child)->get("name")).toStdString()
                                                           : std::string("<null>")) +
                                " childClass=" + ((*child && (*child)->type())
                                    ? (*child)->type()->metadata().name.toStdString() : std::string("<none>")) +
                                " childBase=" + ((*child && (*child)->type())
                                    ? (*child)->type()->metadata().base.toStdString() : std::string("<none>")) +
                                " parentChildren=" + std::to_string((*object)->childCount()) +
                                " offline=" + (offlineService ? "1" : "0"));
                    }
                } else if (property == "addChildAt" && args.size() >= 2) {
                    if (const auto child = std::get_if<AvmObjectPtr>(&args[0]); child && !isOfflineServiceObject(*child)) {
                        if (*child)
                            (*child)->set("__runtimeCreatedDisplayObject", true);
                        result = (*object)->addChildAt(*child, size_t(std::max(0., avmNumber(args[1]))));
                    } else if (const auto child = std::get_if<AvmObjectPtr>(&args[0]))
                        result = *child;
                } else if (property == "removeChild" && !args.empty()) {
                    if (const auto child = std::get_if<AvmObjectPtr>(&args[0]))
                        (*object)->removeChild(*child);
                } else if (property == "removeChildAt" && !args.empty()) {
                    result = (*object)->removeChildAt(size_t(std::max(0., avmNumber(args[0]))));
                } else if (property == "getChildAt" && !args.empty()) {
                    const auto child = (*object)->childAt(size_t(std::max(0., avmNumber(args[0]))));
                    result = child ? AvmValue(child) : AvmValue(std::monostate{});
                } else if (property == "getChildIndex" && !args.empty()) {
                    if (const auto child = std::get_if<AvmObjectPtr>(&args[0]))
                        result = double((*object)->childIndex(*child));
                } else if (property == "setChildIndex" && args.size() >= 2) {
                    if (const auto child = std::get_if<AvmObjectPtr>(&args[0]))
                        (*object)->setChildIndex(*child, size_t(std::max(0., avmNumber(args[1]))));
                } else if (property == "swapChildren" && args.size() >= 2) {
                    const auto first = std::get_if<AvmObjectPtr>(&args[0]);
                    const auto second = std::get_if<AvmObjectPtr>(&args[1]);
                    if (first && second)
                        (*object)->swapChildren(*first, *second);
                } else if ((property == "setTimeout" || property == "setInterval") &&
                           args.size() >= 2) {
                    if (const auto callback = std::get_if<AvmFunction>(&args[0])) {
                        const auto delay = std::max(0., avmNumber(args[1])) / 1000.;
                        const auto id = timers.schedule(delay, property == "setInterval",
                                                        [callback = *callback] { callback({}); });
                        result = double(id);
                    }
                } else if (property == "addFrameScript" && !args.empty()) {
                    auto frameScriptsValue = (*object)->get("__frameScripts");
                    auto frameScripts = std::get_if<AvmObjectPtr>(&frameScriptsValue);
                    if (!frameScripts || !*frameScripts) {
                        auto table = std::make_shared<AvmObject>();
                        (*object)->set("__frameScripts", table);
                        frameScriptsValue = table;
                        frameScripts = std::get_if<AvmObjectPtr>(&frameScriptsValue);
                    }
                    size_t registered = 0;
                    for (size_t i = 0; i + 1 < args.size(); i += 2) {
                        const auto frame = std::max(0., avmNumber(args[i]));
                        if (!frameScripts || !*frameScripts)
                            break;
                        const auto key = QString::number(int(frame));
                        const auto &callback = args[i + 1];
                        if (std::holds_alternative<AvmFunction>(callback) ||
                            std::holds_alternative<AvmEventFunction>(callback) ||
                            (std::holds_alternative<AvmCallablePtr>(callback) &&
                             std::get<AvmCallablePtr>(callback)))
                            (*frameScripts)->set(key, callback);
                        else
                            (*frameScripts)->remove(key);
                        ++registered;
                    }
                    if (traceMethod)
                        Logger::global().scoped("avm2.trace").debug(
                            "method " + std::to_string(body.method) + " registered " +
                            std::to_string(registered) + " frame scripts on " +
                            (*object)->propertyNames().join(",").toStdString());
                } else if (property == "addEventListener" && args.size() >= 2) {
                    const auto event = avmString(args[0]);
                    if (const auto callback = std::get_if<AvmFunction>(&args[1])) {
                        (*object)->addEventListener(event, *callback);
                        Logger::global()
                            .scoped("avm2.event")
                            .debug("registered " + event.toStdString());
                    } else if (const auto callback = std::get_if<AvmEventFunction>(&args[1])) {
                        (*object)->addEventListener(event, *callback);
                    } else if (const auto callback = std::get_if<AvmCallablePtr>(&args[1]);
                               callback && *callback) {
                        (*object)->addEventListener(event, AvmEventFunction(
                            [callback = *callback](const AvmObjectPtr &eventObject) {
                                return avmNumber((*callback)({eventObject}));
                            }));
                    } else {
                        Logger::global()
                            .scoped("avm2.event")
                            .debug("ignored non-callable listener for " + event.toStdString());
                    }
                } else if (property == "dispatchEvent" && !args.empty()) {
                    result = double((*object)->dispatchEvent(avmString(args.front())));
                } else if (property == "removeEventListener" && !args.empty()) {
                    (*object)->removeEventListener(avmString(args[0]));
                } else if (property == "hasEventListener" && !args.empty()) {
                    result = (*object)->hasEventListener(avmString(args[0]));
                } else if (property == "willTrigger" && !args.empty()) {
                    result = (*object)->hasEventListener(avmString(args[0]));
                } else if (property == "removeChildren") {
                    (*object)->removeChildren();
                } else if (property == "appendText" && !args.empty() && (*object)->contains("text")) {
                    (*object)->set("text", avmString((*object)->get("text")) + avmString(args[0]));
                    (*object)->set("htmlText", (*object)->get("text"));
                } else if (property == "replaceSelectedText" && !args.empty() &&
                           (*object)->contains("text")) {
                    auto text = avmString((*object)->get("text"));
                    const auto begin = std::clamp(int(avmNumber((*object)->get("selectionBeginIndex"))),
                                                  0, int(text.size()));
                    const auto end = std::clamp(int(avmNumber((*object)->get("selectionEndIndex"))),
                                                begin, int(text.size()));
                    text.replace(begin, end - begin, avmString(args[0]));
                    (*object)->set("text", text);
                    (*object)->set("htmlText", text);
                    (*object)->set("selectionBeginIndex", double(begin + avmString(args[0]).size()));
                    (*object)->set("selectionEndIndex", (*object)->get("selectionBeginIndex"));
                } else if (property == "setTextFormat" && !args.empty()) {
                    if (const auto format = std::get_if<AvmObjectPtr>(&args.back()); format && *format) {
                        (*object)->set("defaultTextFormat", *format);
                        for (const auto &name : {QString("font"), QString("size"), QString("color"),
                                                 QString("bold"), QString("italic"), QString("align")})
                            (*object)->set("applied_" + name, (*format)->get(name));
                    }
                } else if (property == "getTextFormat" && (*object)->contains("defaultTextFormat")) {
                    result = (*object)->get("defaultTextFormat");
                } else if (property == "getLineText" && !args.empty() && (*object)->contains("text")) {
                    const auto lines = avmString((*object)->get("text")).split('\n');
                    const auto index = int(avmNumber(args.front()));
                    result = index >= 0 && index < lines.size() ? lines[index] : QString();
                } else if (property == "toString" && avmTruthy((*object)->get("__urlVariables"))) {
                    QStringList parts;
                    for (const auto &name : (*object)->propertyNames())
                        if (!name.startsWith("__"))
                            parts << name + "=" + avmString((*object)->get(name));
                    result = parts.join('&');
                } else if ((property == "getBounds" || property == "getRect") && (*object)->contains("width")) {
                    auto bounds = std::make_shared<AvmObject>();
                    bounds->set("x", (*object)->get("x"));
                    bounds->set("y", (*object)->get("y"));
                    const auto width = avmNumber((*object)->get("width")) *
                                       std::abs(avmNumber((*object)->get("scaleX")));
                    const auto height = avmNumber((*object)->get("height")) *
                                        std::abs(avmNumber((*object)->get("scaleY")));
                    const auto angle = avmNumber((*object)->get("rotation")) * 3.141592653589793 / 180.;
                    bounds->set("width", std::abs(width * std::cos(angle)) +
                                             std::abs(height * std::sin(angle)));
                    bounds->set("height", std::abs(width * std::sin(angle)) +
                                              std::abs(height * std::cos(angle)));
                    result = std::move(bounds);
                } else if (property == "load" && !args.empty() &&
                           ((*object)->contains("data") || (*object)->contains("length"))) {
                    const auto request = std::get_if<AvmObjectPtr>(&args.front());
                    auto path = request && *request ? avmString((*request)->get("url")) : QString();
                    if (path.startsWith("http://") || path.startsWith("https://")) {
                        (*object)->set("error", QString("network access disabled"));
                        (*object)->dispatchEvent("ioError");
                        break;
                    }
                    if (!QDir::isAbsolutePath(path) && !assetRoot.isEmpty())
                        path = QDir(assetRoot).filePath(path);
                    QFile file(path);
                    if (file.open(QIODevice::ReadOnly)) {
                        const auto bytes = file.readAll();
                        if ((*object)->contains("data"))
                            (*object)->set("data", QString::fromUtf8(bytes));
                        (*object)->set("length", double(bytes.size()));
                        (*object)->set("bytesLoaded", double(bytes.size()));
                        (*object)->set("bytesTotal", double(bytes.size()));
                        (*object)->dispatchEvent("complete");
                    } else {
                        (*object)->dispatchEvent("ioError");
                    }
                } else if (property == "load" && !args.empty() && (*object)->contains("content")) {
                    const auto request = std::get_if<AvmObjectPtr>(&args.front());
                    auto path = request && *request ? avmString((*request)->get("url")) : QString();
                    const auto infoValue = (*object)->get("contentLoaderInfo");
                    const auto info = std::get_if<AvmObjectPtr>(&infoValue);
                    if (path.startsWith("http://") || path.startsWith("https://")) {
                        if (info && *info) (*info)->set("error", QString("network access disabled"));
                        (*object)->dispatchEvent("ioError");
                        break;
                    }
                    if (!QDir::isAbsolutePath(path) && !assetRoot.isEmpty())
                        path = QDir(assetRoot).filePath(path);
                    QFile file(path);
                    if (file.open(QIODevice::ReadOnly)) {
                        auto content = std::make_shared<AvmObject>();
                        content->set("url", path);
                        content->set("bytesLoaded", double(file.size()));
                        (*object)->set("content", content);
                        if (info && *info) {
                            (*info)->set("content", content);
                            (*info)->set("url", path);
                            (*info)->set("bytesLoaded", double(file.size()));
                            (*info)->set("bytesTotal", double(file.size()));
                            (*info)->dispatchEvent("complete");
                        }
                        (*object)->dispatchEvent("complete");
                    } else {
                        if (info && *info) (*info)->dispatchEvent("ioError");
                        (*object)->dispatchEvent("ioError");
                    }
                } else {
                    const auto callable = (*object)->get(property);
                    if (traceCalls &&
                        std::holds_alternative<std::monostate>(callable)) {
                        const auto type = (*object)->type();
                        Logger::global().scoped("avm2.trace").debug(
                            "unresolved call " + property.toStdString() + " on object properties=" +
                            (*object)->propertyNames().join(",").toStdString() +
                            " class=" + (type ? type->metadata().name.toStdString() : "<none>") +
                            " base=" + (type ? type->metadata().base.toStdString() : "<none>"));
                    }
                    result = invokeAvmCall(callable, args);
                    if (!traceResultProperty.isEmpty() && property == traceResultProperty) {
                        if (const auto resultObject = std::get_if<AvmObjectPtr>(&result);
                            resultObject && *resultObject) {
                            const auto scalars = (*resultObject)->debugScalarState(128);
                            Logger::global().scoped("avm2.trace").debug(
                                "result " + property.toStdString() + " properties=" +
                                (*resultObject)->propertyNames().join(",").toStdString() +
                                " scalars=" +
                                QJsonDocument(scalars).toJson(QJsonDocument::Compact).toStdString());
                        } else {
                            Logger::global().scoped("avm2.trace").debug(
                                "result " + property.toStdString() +
                                " kind=" + std::to_string(result.index()) +
                                " value=" + avmString(result).left(120).toStdString());
                        }
                    }
                }
                if (op == 0x46 || op == 0x4c)
                    stack.push_back(std::move(result));
                break;
            }
            case 0x43:   // callmethod
            case 0x44:   // callstatic
            case 0x4b:   // callsuperid
            case 0x4d: { // callinterface
                const auto methodIndex = readSourceOperand(instructionStart, 0);
                const auto count = readSourceOperand(instructionStart, 1);
                auto args = popVmArguments(count, pop);
                const auto receiver = pop();
                AvmValue result = std::monostate{};
                if (op == 0x44) {
                    const auto target = std::find_if(abc.bodies.cbegin(), abc.bodies.cend(),
                                                    [methodIndex](const Body &candidate) {
                                                        return candidate.method == methodIndex;
                                                    });
                    if (target == abc.bodies.cend())
                        fail("AVM2 callstatic method index out of bounds");
                    std::vector<AvmValue> callArgs;
                    callArgs.reserve(args.size() + 1);
                    callArgs.push_back(receiver);
                    callArgs.insert(callArgs.end(), args.begin(), args.end());
                    result = run(*target, callArgs);
                } else if (const auto object = std::get_if<AvmObjectPtr>(&receiver);
                           object && *object) {
                    result = invokeAvmCall((*object)->get("method" + QString::number(methodIndex)), args);
                }
                stack.push_back(std::move(result));
                break;
            }
            case 0x4a: { // constructprop
                const auto index = readSourceOperand(instructionStart, 0);
                const auto count = readSourceOperand(instructionStart, 1);
                if (index >= abc.names.size())
                    fail("Invalid AVM2 constructor name");
                auto constructorArgs = popVmArguments(count, pop);
                auto receiver = pop();
                auto object = std::get_if<AvmObjectPtr>(&receiver);
                if (!object || !*object)
                    fail("AVM2 constructor receiver is not an object");
                const auto rawProperty = abc.names[index];
                auto property = rawProperty;
                const auto namespaceSeparator = rawProperty.lastIndexOf("::");
                if (namespaceSeparator >= 0)
                    property = rawProperty.mid(namespaceSeparator + 2);
                if (traceMethod)
                    Logger::global().scoped("avm2.trace").debug(
                        "method " + std::to_string(body.method) + " construct " +
                        property.toStdString() + " argc=" + std::to_string(constructorArgs.size()));
                if (traceProvider &&
                    isProviderTraceName(rawProperty)) {
                    Logger::global().scoped("avm2.provider").debug(
                        "method " + std::to_string(body.method) + " construct=" +
                        rawProperty.toStdString() + " argc=" +
                        std::to_string(constructorArgs.size()) +
                        " receiverMembers=" + (*object)->propertyNames().join(',').toStdString());
                }
                auto constructorValue = (*object)->get(property);
                if (const auto constructorObject = std::get_if<AvmObjectPtr>(&constructorValue);
                    constructorObject && *constructorObject)
                    constructorValue = (*constructorObject)->get("__construct");
                auto constructor = std::get_if<AvmConstructor>(&constructorValue);
                if (!constructor && global && global != *object) {
                    const auto fallback = global->get(property);
                    if (const auto fallbackObject = std::get_if<AvmObjectPtr>(&fallback);
                        fallbackObject && *fallbackObject)
                        constructorValue = (*fallbackObject)->get("__construct");
                    constructor = std::get_if<AvmConstructor>(&constructorValue);
                }
            const bool unresolvedConstructor = !constructor;
            auto instance = constructor ? (*constructor)() : std::make_shared<AvmObject>();
            if (unresolvedConstructor) {
                instance->set("__offlineService", true);
                installEventDispatcherMethods(instance);
                installOfflineServiceMethods(instance);
                Logger::global().scoped("avm2.bootstrap").debug(
                    "constructed unresolved local service object " + property.toStdString() +
                    (traceOffline
                         ? " object=" + QString::number(quintptr(instance.get()), 16).toStdString()
                         : std::string()));
                if (traceOffline) {
                    const auto receiverObject = std::get_if<AvmObjectPtr>(&receiver);
                    const auto globalValue = global ? global->get(property) : AvmValue{};
                    const auto globalObject = std::get_if<AvmObjectPtr>(&globalValue);
                    const auto globalConstructor = globalObject && *globalObject
                                                       ? (*globalObject)->get("__construct")
                                                       : AvmValue{};
                    QStringList matchingClasses;
                    for (const auto &candidate : classes)
                        if (candidate->metadata().name == property ||
                            candidate->metadata().name.endsWith("::" + property))
                            matchingClasses << candidate->metadata().name;
                    Logger::global().scoped("avm2.offline").debug(
                        "unresolved constructor raw=" + rawProperty.toStdString() +
                        " receiverClass=" + (receiverObject && *receiverObject &&
                                                      (*receiverObject)->type()
                                                  ? (*receiverObject)->type()->metadata().name.toStdString()
                                                  : std::string("<none>")) +
                        " receiverCtorType=" +
                        std::to_string(receiverObject && *receiverObject
                                           ? (*receiverObject)->get("__construct").index()
                                           : size_t(0)) +
                        " globalType=" + std::to_string(globalValue.index()) +
                        " globalCtorType=" + std::to_string(globalConstructor.index()) +
                        " runtimeClasses=" + matchingClasses.join(',').toStdString());
                }
            }
            if ((property == "Array" || property.startsWith("Vector")) && instance) {
                    if (constructorArgs.size() == 1 &&
                        !std::holds_alternative<AvmObjectPtr>(constructorArgs.front()))
                        instance->set("length", std::max(0., avmNumber(constructorArgs.front())));
                    else
                        instance->set("length", double(constructorArgs.size()));
                    if (property.startsWith("Vector")) {
                        instance->set("__vector", true);
                        instance->set("fixed", false);
                        const auto typeStart = property.indexOf(".<");
                        if (typeStart >= 0 && property.endsWith(">"))
                            instance->set("__vectorType",
                                          property.mid(typeStart + 2, property.size() - typeStart - 3));
                        for (size_t i = 0; i < constructorArgs.size(); ++i)
                            instance->set(QString::number(i), constructorArgs[i]);
                }
            } else if ((property == "Event" || property == "MouseEvent" ||
                        property == "KeyboardEvent" || property == "TimerEvent") && instance) {
                instance->set("type", constructorArgs.empty() ? AvmValue(QString()) : constructorArgs[0]);
                instance->set("bubbles", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(false));
                instance->set("cancelable", constructorArgs.size() > 2 ? constructorArgs[2] : AvmValue(false));
                instance->set("target", std::monostate{});
                instance->set("currentTarget", std::monostate{});
                instance->set("eventPhase", 2.);
                instance->set("defaultPrevented", false);
                instance->set("propagationStopped", false);
                instance->set("immediatePropagationStopped", false);
                instance->set("stopPropagation", AvmFunction([instance](const std::vector<double> &) {
                    instance->set("propagationStopped", true);
                    return 0.;
                }));
                instance->set("stopImmediatePropagation", AvmFunction([instance](const std::vector<double> &) {
                    instance->set("propagationStopped", true);
                    instance->set("immediatePropagationStopped", true);
                    return 0.;
                }));
                instance->set("preventDefault", AvmFunction([instance](const std::vector<double> &) {
                    if (avmTruthy(instance->get("cancelable")))
                        instance->set("defaultPrevented", true);
                    return 0.;
                }));
                if (property == "MouseEvent") {
                    instance->set("localX", constructorArgs.size() > 3 ? constructorArgs[3] : AvmValue(0.));
                    instance->set("localY", constructorArgs.size() > 4 ? constructorArgs[4] : AvmValue(0.));
                    instance->set("buttonDown", constructorArgs.size() > 5 ? constructorArgs[5] : AvmValue(false));
                    instance->set("delta", constructorArgs.size() > 6 ? constructorArgs[6] : AvmValue(0.));
                    instance->set("ctrlKey", constructorArgs.size() > 7 ? constructorArgs[7] : AvmValue(false));
                    instance->set("altKey", constructorArgs.size() > 8 ? constructorArgs[8] : AvmValue(false));
                    instance->set("shiftKey", constructorArgs.size() > 9 ? constructorArgs[9] : AvmValue(false));
                } else if (property == "KeyboardEvent") {
                    instance->set("charCode", constructorArgs.size() > 3 ? constructorArgs[3] : AvmValue(0.));
                    instance->set("keyCode", constructorArgs.size() > 4 ? constructorArgs[4] : AvmValue(0.));
                    instance->set("keyLocation", constructorArgs.size() > 5 ? constructorArgs[5] : AvmValue(0.));
                    instance->set("ctrlKey", constructorArgs.size() > 6 ? constructorArgs[6] : AvmValue(false));
                    instance->set("altKey", constructorArgs.size() > 7 ? constructorArgs[7] : AvmValue(false));
                    instance->set("shiftKey", constructorArgs.size() > 8 ? constructorArgs[8] : AvmValue(false));
                }
            } else if ((property == "XML" || property == "XMLList") && instance) {
                instance->set("__xml", constructorArgs.empty()
                                              ? AvmValue(QString())
                                              : AvmValue(avmString(constructorArgs.front())));
            } else if (property == "Point" && instance) {
                instance->set("x", constructorArgs.size() > 0 ? constructorArgs[0] : AvmValue(0.));
                instance->set("y", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(0.));
                instance->set("length", AvmFunction([instance](const std::vector<double> &) {
                    const auto x = avmNumber(instance->get("x"));
                    const auto y = avmNumber(instance->get("y"));
                    return std::sqrt(x * x + y * y);
                }));
                instance->set("offset", AvmFunction([instance](const std::vector<double> &v) {
                    if (!v.empty()) instance->set("x", avmNumber(instance->get("x")) + v[0]);
                    if (v.size() > 1) instance->set("y", avmNumber(instance->get("y")) + v[1]);
                    return 0.;
                }));
                instance->set("normalize", AvmFunction([instance](const std::vector<double> &v) {
                    const auto length = std::sqrt(std::pow(avmNumber(instance->get("x")), 2.) +
                                                  std::pow(avmNumber(instance->get("y")), 2.));
                    const auto target = v.empty() ? 1. : v[0];
                    if (length > 0.) {
                        instance->set("x", avmNumber(instance->get("x")) / length * target);
                        instance->set("y", avmNumber(instance->get("y")) / length * target);
                    }
                    return 0.;
                }));
            } else if (property == "Rectangle" && instance) {
                instance->set("x", constructorArgs.size() > 0 ? constructorArgs[0] : AvmValue(0.));
                instance->set("y", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(0.));
                instance->set("width", constructorArgs.size() > 2 ? constructorArgs[2] : AvmValue(0.));
                instance->set("height", constructorArgs.size() > 3 ? constructorArgs[3] : AvmValue(0.));
                instance->set("contains", AvmFunction([instance](const std::vector<double> &v) {
                    if (v.size() < 2) return 0.;
                    const auto x = avmNumber(instance->get("x"));
                    const auto y = avmNumber(instance->get("y"));
                    const auto w = avmNumber(instance->get("width"));
                    const auto h = avmNumber(instance->get("height"));
                    return (v[0] >= x && v[1] >= y && v[0] < x + w && v[1] < y + h) ? 1. : 0.;
                }));
                instance->set("inflate", AvmFunction([instance](const std::vector<double> &v) {
                    if (v.size() > 0) {
                        instance->set("x", avmNumber(instance->get("x")) - v[0]);
                        instance->set("width", avmNumber(instance->get("width")) + 2. * v[0]);
                    }
                    if (v.size() > 1) {
                        instance->set("y", avmNumber(instance->get("y")) - v[1]);
                        instance->set("height", avmNumber(instance->get("height")) + 2. * v[1]);
                    }
                    return 0.;
                }));
            } else if (property == "Matrix" && instance) {
                instance->set("a", constructorArgs.size() > 0 ? constructorArgs[0] : AvmValue(1.));
                instance->set("b", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(0.));
                instance->set("c", constructorArgs.size() > 2 ? constructorArgs[2] : AvmValue(0.));
                instance->set("d", constructorArgs.size() > 3 ? constructorArgs[3] : AvmValue(1.));
                instance->set("tx", constructorArgs.size() > 4 ? constructorArgs[4] : AvmValue(0.));
                instance->set("ty", constructorArgs.size() > 5 ? constructorArgs[5] : AvmValue(0.));
                instance->set("identity", AvmFunction([instance](const std::vector<double> &) {
                    instance->set("a", 1.); instance->set("b", 0.); instance->set("c", 0.);
                    instance->set("d", 1.); instance->set("tx", 0.); instance->set("ty", 0.);
                    return 0.;
                }));
                instance->set("translate", AvmFunction([instance](const std::vector<double> &v) {
                    if (v.size() > 0) instance->set("tx", avmNumber(instance->get("tx")) + v[0]);
                    if (v.size() > 1) instance->set("ty", avmNumber(instance->get("ty")) + v[1]);
                    return 0.;
                }));
                instance->set("scale", AvmFunction([instance](const std::vector<double> &v) {
                    instance->set("a", avmNumber(instance->get("a")) * (v.empty() ? 1. : v[0]));
                    instance->set("d", avmNumber(instance->get("d")) * (v.size() > 1 ? v[1] : 1.));
                    return 0.;
                }));
                instance->set("rotate", AvmFunction([instance](const std::vector<double> &v) {
                    const auto angle = v.empty() ? 0. : v[0];
                    const auto cs = std::cos(angle), sn = std::sin(angle);
                    const auto a = avmNumber(instance->get("a")), d = avmNumber(instance->get("d"));
                    instance->set("a", a * cs); instance->set("b", a * sn);
                    instance->set("c", -d * sn); instance->set("d", d * cs);
                    return 0.;
                }));
            } else if (property == "ColorTransform" && instance) {
                instance->set("redMultiplier", constructorArgs.size() > 0 ? constructorArgs[0] : AvmValue(1.));
                instance->set("greenMultiplier", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(1.));
                instance->set("blueMultiplier", constructorArgs.size() > 2 ? constructorArgs[2] : AvmValue(1.));
                instance->set("alphaMultiplier", constructorArgs.size() > 3 ? constructorArgs[3] : AvmValue(1.));
                instance->set("redOffset", constructorArgs.size() > 4 ? constructorArgs[4] : AvmValue(0.));
                instance->set("greenOffset", constructorArgs.size() > 5 ? constructorArgs[5] : AvmValue(0.));
                instance->set("blueOffset", constructorArgs.size() > 6 ? constructorArgs[6] : AvmValue(0.));
                instance->set("alphaOffset", constructorArgs.size() > 7 ? constructorArgs[7] : AvmValue(0.));
                instance->set("identity", AvmFunction([instance](const std::vector<double> &) {
                    for (const auto &name : {QString("redMultiplier"), QString("greenMultiplier"),
                                             QString("blueMultiplier"), QString("alphaMultiplier")})
                        instance->set(name, 1.);
                    for (const auto &name : {QString("redOffset"), QString("greenOffset"),
                                             QString("blueOffset"), QString("alphaOffset")})
                        instance->set(name, 0.);
                    return 0.;
                }));
                instance->set("concat", AvmFunction([instance](const std::vector<double> &v) {
                    if (v.size() < 8)
                        return 0.;
                    const auto names = {QString("redMultiplier"), QString("greenMultiplier"),
                                        QString("blueMultiplier"), QString("alphaMultiplier")};
                    const auto offsets = {QString("redOffset"), QString("greenOffset"),
                                          QString("blueOffset"), QString("alphaOffset")};
                    for (int i = 0; i < 4; ++i) {
                        instance->set(*std::next(names.begin(), i),
                                      avmNumber(instance->get(*std::next(names.begin(), i))) * v[i]);
                        instance->set(*std::next(offsets.begin(), i),
                                      avmNumber(instance->get(*std::next(offsets.begin(), i))) + v[i + 4]);
                    }
                    return 0.;
                }));
            } else if (property == "BitmapData" && instance) {
                instance->set("width", constructorArgs.size() > 0 ? constructorArgs[0] : AvmValue(0.));
                instance->set("height", constructorArgs.size() > 1 ? constructorArgs[1] : AvmValue(0.));
                if (constructorArgs.size() > 2)
                    instance->set("fillColor", constructorArgs[2]);
            } else if (property == "Sound" && instance) {
                instance->set("assetId", constructorArgs.empty() ? AvmValue(0.) : constructorArgs[0]);
                if (constructorArgs.size() > 1)
                    instance->set("bytesTotal", constructorArgs[1]);
            } else if (property == "SharedObject" && instance) {
                auto data = std::make_shared<AvmObject>();
                const auto statePath = assetRoot.isEmpty()
                                           ? QString()
                                           : QDir(assetRoot).filePath(".native-swf-sharedobject.json");
                if (!statePath.isEmpty()) {
                    QFile state(statePath);
                    if (state.open(QIODevice::ReadOnly)) {
                        QJsonParseError error;
                        const auto document = QJsonDocument::fromJson(state.readAll(), &error);
                        if (error.error == QJsonParseError::NoError && document.isObject())
                            data->restoreSnapshot(document.object());
                    }
                }
                instance->set("data", data);
                instance->set("flush", AvmFunction([data, statePath](const std::vector<double> &) {
                    if (!statePath.isEmpty()) {
                        QSaveFile state(statePath);
                        if (state.open(QIODevice::WriteOnly)) {
                            const auto bytes = QJsonDocument(data->snapshot()).toJson();
                            state.write(bytes);
                            state.commit();
                        }
                    }
                    return 0.;
                }));
                instance->set("clear", AvmFunction([data, statePath](const std::vector<double> &) {
                    data->clear();
                    if (!statePath.isEmpty())
                        QFile::remove(statePath);
                    return 0.;
                }));
            } else if (property == "Date" && instance && !constructorArgs.empty()) {
                if (const auto number = std::get_if<double>(&constructorArgs[0]))
                    instance->set("time", *number);
                else if (const auto string = std::get_if<QString>(&constructorArgs[0])) {
                    const auto parsed = QDateTime::fromString(*string, Qt::ISODate);
                    if (parsed.isValid())
                        instance->set("time", double(parsed.toMSecsSinceEpoch()));
                }
            } else if (property == "URLRequest" && instance) {
                instance->set("url", constructorArgs.empty() ? AvmValue(QString()) : constructorArgs[0]);
                instance->set("method", QString("GET"));
                instance->set("data", std::monostate{});
                instance->set("requestHeaders", std::make_shared<AvmObject>());
            } else if (property == "URLVariables" && instance) {
                instance->set("__urlVariables", true);
                if (!constructorArgs.empty() && std::holds_alternative<QString>(constructorArgs[0])) {
                    const auto query = std::get<QString>(constructorArgs[0]);
                    for (const auto &part : query.split('&', Qt::SkipEmptyParts)) {
                        const auto pair = part.split('=', Qt::KeepEmptyParts);
                        if (pair.size() >= 2)
                            instance->set(pair[0], pair.mid(1).join('='));
                    }
                }
                instance->set("toString", AvmFunction([](const std::vector<double> &) { return 0.; }));
            }
                stack.emplace_back(std::move(instance));
                break;
            }
            case 0x40: { // newfunction
                const auto method = readSourceOperand(instructionStart, 0);
                auto target = std::find_if(abc.bodies.begin(), abc.bodies.end(),
                                           [method](const Body &candidate) {
                                               return candidate.method == method;
                                           });
                if (target == abc.bodies.end())
                    fail("Invalid AVM2 function method");
                const auto *targetBody = &*target;
                stack.emplace_back(std::make_shared<AvmCallable>(
                    [this, targetBody](const std::vector<AvmValue> &values) {
                        try {
                            return run(*targetBody, values);
                        } catch (const std::exception &error) {
                            Logger::global().scoped("avm2.event").debug(
                                "callback " + std::to_string(targetBody->method) +
                                " failed: " + error.what());
                            return AvmValue(std::monostate{});
                        }
                    }));
                break;
            }
            case 0x41: { // call
                const auto count = readSourceOperand(instructionStart, 0);
                auto args = popVmArguments(count, pop);
                const auto function = pop();
                stack.push_back(invokeAvmCall(function, args));
                break;
            }
            case 0x45:   // callsuper
            case 0x4e: { // callsupervoid
                const auto index = readSourceOperand(instructionStart, 0);
                const auto count = readSourceOperand(instructionStart, 1);
                if (index >= abc.names.size())
                    fail("Invalid AVM2 super method name");
                auto args = popVmArguments(count, pop);
                if (locals.empty() || !std::holds_alternative<AvmObjectPtr>(locals[0]))
                    fail("AVM2 callsuper has no receiver");
                const auto receiver = std::get<AvmObjectPtr>(locals[0]);
                const auto result = invokeAvmCall(receiver->get(abc.names[index]), args);
                if (op == 0x45)
                    stack.push_back(result);
                break;
            }
            case 0x42: { // construct
                const auto count = readSourceOperand(instructionStart, 0);
                auto constructorArgs = popVmArguments(count, pop);
                const auto constructor = pop();
                const auto constructResult = [&](const AvmValue &value) -> AvmObjectPtr {
                    if (const auto native = std::get_if<AvmConstructor>(&value))
                        return (*native)();
                    if (const auto callable = std::get_if<AvmCallablePtr>(&value); callable && *callable) {
                        const auto result = (**callable)(constructorArgs);
                        if (const auto object = std::get_if<AvmObjectPtr>(&result); object && *object)
                            return *object;
                        return std::make_shared<AvmObject>();
                    }
                    if (const auto function = std::get_if<AvmFunction>(&value)) {
                        std::vector<double> numeric;
                        numeric.reserve(constructorArgs.size());
                        for (const auto &argument : constructorArgs)
                            numeric.push_back(avmNumber(argument));
                        (void)(*function)(numeric);
                        return std::make_shared<AvmObject>();
                    }
                    if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object) {
                        const auto callableValue = (*object)->get("__construct");
                        if (const auto native = std::get_if<AvmConstructor>(&callableValue))
                            return (*native)();
                        if (const auto callable = std::get_if<AvmCallablePtr>(&callableValue);
                            callable && *callable) {
                            const auto result = (**callable)(constructorArgs);
                            if (const auto instance = std::get_if<AvmObjectPtr>(&result);
                                instance && *instance)
                                return *instance;
                            return std::make_shared<AvmObject>();
                        }
                        if (const auto function = std::get_if<AvmFunction>(&callableValue)) {
                            std::vector<double> numeric;
                            numeric.reserve(constructorArgs.size());
                            for (const auto &argument : constructorArgs)
                                numeric.push_back(avmNumber(argument));
                            (void)(*function)(numeric);
                            return std::make_shared<AvmObject>();
                        }
                        Logger::global().scoped("avm2.bootstrap").debug(
                            "method " + std::to_string(body.method) +
                            " object construct has no callable __construct (properties=" +
                            (*object)->propertyNames().join(", ").toStdString() + ")");
                        // Some obfuscated producers emit `construct` after a
                        // failed multiname lookup.  The operand is then the
                        // global object rather than a class object.  Keep the
                        // startup path alive with an ordinary instance while
                        // retaining the scoped diagnostic for corpus triage.
                        return std::make_shared<AvmObject>();
                    }
                    Logger::global().scoped("avm2.bootstrap").debug(
                        "method " + std::to_string(body.method) + " construct operand kind=" +
                        std::to_string(value.index()));
                    fail("AVM2 value is not constructible");
                    return std::make_shared<AvmObject>();
                };
                stack.emplace_back(constructResult(constructor));
                break;
            }
        case 0x47:
        case 0x48: {
            const auto &instruction = instructionForDispatch(op);
            const auto result = dispatchCanonicalVmInstruction(instruction);
            if (result == VmExecutionResult::ReturnedVoid)
                return std::monostate{};
            if (result == VmExecutionResult::ReturnedValue && !stack.empty())
                return std::move(stack.back());
            if (result == VmExecutionResult::Failed)
                fail("AVM2 returnvalue operand stack underflow");
            fail("ABC return did not execute through the shared VM");
            return std::monostate{};
        }
            case 0x62: // getlocal
            case 0xd0:
            case 0xd1:
            case 0xd2:
            case 0xd3: { // getlocal0-3
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction && op == 0x62)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC local load did not execute through the shared VM");
                break;
            }
            case 0x77: // convert_o
            case 0xe6: // convert_o (wide opcode spelling)
                break;
            case 0x78: // checkfilter
            case 0x8a: // checkfilter producer spelling
            case 0xe7: // checkfilter (wide opcode spelling)
                break;
            case 0xb2:   // istype
            case 0xe8: { // istype (wide opcode spelling)
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (!executeVmValueOperation(instruction, stack, pop,
                                             evaluateUnaryOperation,
                                             evaluateBinaryOperation))
                    fail("ABC istype did not execute through the shared VM");
                break;
            }
            case 0x80:   // coerce
            case 0x86: { // astype
                readSourceOperand(instructionStart, 0);
                break;
            }
            case 0x82: // coerce_a
            case 0x89: // coerce_o
                break;
            case 0x63: // setlocal
            case 0xd4:
            case 0xd5:
            case 0xd6:
            case 0xd7: { // setlocal0-3
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction && op == 0x63)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (stack.empty())
                    (void)pop(); // preserve the AVM2 operand-stack underflow diagnostic
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC local store did not execute through the shared VM");
                break;
            }
            case 0x50:
            case 0x51:
            case 0x52:
            case 0x70:
            case 0x71:
            case 0x72:
            case 0x73:
            case 0x74:
            case 0x75:
            case 0x76:
            case 0x79:
            case 0x7a:
            case 0x7b:
            case 0x81:
            case 0x83:
            case 0x84:
            case 0x85:
            case 0x88:
            case 0x95:
            case 0xdf:
            case 0xe0:
            case 0xe1:
            case 0xe2:
            case 0xe3:
            case 0xe4:
            case 0xe5:
            case 0x90:
            case 0x91:
            case 0x93:
            case 0x96:
            case 0x97:
            case 0xc0:
            case 0xc1:
            case 0xc4:
            case 0x9a:
            case 0x1e:
            case 0x23:
            case 0x9b:
            case 0x9c:
            case 0x9d:
            case 0x9e:
            case 0x9f:
            case 0xa0:
            case 0xa1:
            case 0xa2:
            case 0xa3:
            case 0xa4:
            case 0xa5:
            case 0xa6:
            case 0xa7:
            case 0xa8:
            case 0xa9:
            case 0xaa:
            case 0xab:
            case 0xac:
            case 0xad:
            case 0xae:
            case 0xaf:
            case 0xb0:
            case 0xb1:
            case 0x87:
            case 0xb3:
            case 0xb4:
            case 0x98:
            case 0xc5:
            case 0xc6:
            case 0xc7:
            case 0xe9:
            case 0xea: {
                const auto &instruction = instructionForDispatch(op);
                if (!executeVmValueOperation(instruction, stack, pop,
                                             evaluateUnaryOperation,
                                             evaluateBinaryOperation))
                    fail("ABC value opcode did not execute through the shared VM");
                break;
            }
            case 0xb5:
            case 0xb6:
            case 0xb7:
            case 0xb8:
            case 0xb9: { // ES4 numeric operations with number context
                readSourceOperand(instructionStart, 0);
                const auto &instruction = instructionForDispatch(op);
                if (!executeVmValueOperation(instruction, stack, pop,
                                             evaluateUnaryOperation,
                                             evaluateBinaryOperation))
                    fail("ABC numeric-context opcode did not execute through the shared VM");
                break;
            }
            case 0x8f: { // negate_p: consume number context, then negate
                readSourceOperand(instructionStart, 0);
                const auto &instruction = instructionForDispatch(op);
                if (!executeVmValueOperation(instruction, stack, pop,
                                             evaluateUnaryOperation,
                                             evaluateBinaryOperation))
                    fail("ABC numeric-context unary opcode did not execute through the shared VM");
                break;
            }
            case 0x92:   // inclocal
            case 0x94:   // declocal (standard spelling)
            case 0xeb:   // declocal_i (producer spelling)
            case 0xed:   // declocal (wide producer spelling)
            case 0xc2:   // inclocal_i (standard extended opcode)
            case 0xc3: { // declocal_i
                const auto &instruction = instructionForDispatch(op);
                if (!decodedInstruction)
                    fallbackInstruction.immediate = readSourceOperand(instructionStart, 0);
                if (dispatchCanonicalVmInstruction(instruction) !=
                    VmExecutionResult::Executed)
                    fail("ABC local update did not execute through the shared VM");
                break;
            }
            default:
                fail(QString("Unsupported AVM2 opcode 0x%1").arg(op, 2, 16, QChar('0')));
                }
            }
        } catch (const std::exception &error) {
            const auto thrown = dynamic_cast<const AvmThrown *>(&error);
            const auto thrownValue = thrown ? thrown->value : AvmValue(QString::fromUtf8(error.what()));
            const auto matchesType = [&](const Body::Exception &entry) {
                if (!entry.type || !thrown)
                    return entry.type == 0;
                if (entry.type >= abc.names.size())
                    return false;
                const auto typeName = avmPropertyName(abc.names[entry.type]);
                if (const auto object = std::get_if<AvmObjectPtr>(&thrownValue); object && *object)
                    return (*object)->type() && (*object)->type()->inherits(typeName);
                if (typeName == "Object")
                    return true;
                if (typeName == "String")
                    return std::holds_alternative<QString>(thrownValue);
                if (typeName == "Number" || typeName == "int" || typeName == "uint")
                    return std::holds_alternative<double>(thrownValue);
                if (typeName == "Boolean")
                    return std::holds_alternative<bool>(thrownValue);
                return false;
            };
            const Body::Exception *handler = nullptr;
            for (const auto &candidate : body.handlers) {
                if (instructionStart < qsizetype(candidate.from) ||
                    instructionStart >= qsizetype(candidate.to) || !matchesType(candidate))
                    continue;
                if (!handler || candidate.to - candidate.from < handler->to - handler->from)
                    handler = &candidate;
            }
            if (!handler)
                throw;
            stack.clear();
            stack.push_back(thrownValue);
            pc = qsizetype(handler->target);
            continue;
        }
        if (decodedInstruction && !pcSetByBranch) {
            pc = qsizetype(decodedInstruction->nextOffset);
            ++decodedInstructionCursor;
        }
        if (pc < 0 || pc > body.code.size()) {
            Logger::global().scoped("avm2.branch").warn(
                QString("invalid target %1 after opcode 0x%2 at byte %3 in method %4; terminating method")
                    .arg(pc).arg(currentOp, 2, 16, QChar('0')).arg(instructionStart).arg(body.method)
                    .toStdString());
            pc = body.code.size();
            recoveredInvalidBranch = true;
        }
    }
    if (recoveredInvalidBranch)
        return std::monostate{};
    fail("AVM2 method has no return");
    return std::monostate{};
}

size_t Avm2Interpreter::dispatchGlobalEvent(const QString &event,
                                            const std::vector<double> &arguments) const {
    const bool keyboard = event == "keyDown" || event == "keyUp" ||
                          event == "KeyboardEvent.KEY_DOWN" || event == "KeyboardEvent.KEY_UP";
    const bool enterFrame = event == "enterFrame" || event == "Event.ENTER_FRAME";
    const auto onStage = [enterFrame](const AvmObjectPtr &target) {
        return target && (!enterFrame || !target->contains("__timelineOwner") ||
                          avmTruthy(target->get("__timelinePlaced")));
    };
    const bool traceDispatch = NSR_TRACE_ENABLED("NSR_TRACE_EVENT_DISPATCH");
    if (traceDispatch && enterFrame && stageObject)
        Logger::global().scoped("avm2.event").debug(
            "broadcast " + event.toStdString() + " to stage listeners=" +
            stageObject->eventListenerNames().join(',').toStdString());
    if (traceDispatch && enterFrame) {
        for (const auto &target : eventTargets) {
            if (!target || !target->eventListenerNames().contains(event))
                continue;
            const auto type = target->type();
            Logger::global().scoped("avm2.event").debug(
                "enterFrame target sameAsStage=" + std::to_string(target == stageObject) +
                " isStage=" + std::to_string(avmTruthy(target->get("isStage"))) +
                " character=" + std::to_string(int(avmNumber(target->get("characterId")))) +
                " name=" + avmString(target->get("name")).toStdString() +
                " class=" + (type ? type->metadata().name.toStdString() : std::string("<none>")));
        }
    }
    if (keyboard) {
        size_t focusedDelivered = 0;
        for (const auto &target : eventTargets)
            if (onStage(target) && avmTruthy(target->get("focused")))
                focusedDelivered += target->dispatchEvent(event, arguments);
        if (focusedDelivered)
            return focusedDelivered;
    }
    size_t delivered = globalState ? globalState->dispatchEvent(event, arguments) : 0;
    if (stageObject && stageObject != globalState)
        delivered += stageObject->dispatchEvent(event, arguments);
    for (const auto &target : eventTargets)
        if (onStage(target) && target != stageObject && target != globalState &&
            (!keyboard || !avmTruthy(target->get("focused"))))
            delivered += target->dispatchEvent(event, arguments);
    if (traceDispatch && enterFrame)
        Logger::global().scoped("avm2.event").debug(
            "broadcast " + event.toStdString() + " delivered=" + std::to_string(delivered));
    return delivered;
}

size_t Avm2Interpreter::dispatchPointerEvent(const QString &event, double x, double y,
                                             const std::vector<double> &arguments) const {
    // Newest display instances are topmost. A target that exposes the
    // standard hitTestPoint method receives the event and bubbles it through
    // its parent chain; stage/global listeners remain the safe fallback.
    AvmObjectPtr fallbackTarget;
    for (auto it = eventTargets.crbegin(); it != eventTargets.crend(); ++it) {
        const auto &target = *it;
        if (!target || !avmTruthy(target->get("visible")) ||
            !avmTruthy(target->get("mouseEnabled")))
            continue;
        const auto hitTest = target->get("hitTestPoint");
        if (!std::holds_alternative<AvmFunction>(hitTest) ||
            !avmTruthy(avmCall(hitTest, {x, y})))
            continue;
        if (!fallbackTarget)
            fallbackTarget = target;
        // Several class-backed timeline wrappers have stage-sized fallback
        // bounds. Prefer a later, more specific hit object that actually owns
        // this event; otherwise an inert wrapper can swallow a menu click.
        if (!target->hasEventListener(event) &&
            !target->hasEventListener("click"))
            continue;
        if (target->contains("characterId"))
            Logger::global().scoped("avm2.event").debug(
                "pointer " + event.toStdString() + " hit timeline character " +
                std::to_string(int(avmNumber(target->get("characterId")))) +
                " listeners=" + target->eventListenerNames().join(',').toStdString());
        // A hit target receives the event first. Stage and global listeners
        // still observe the same pointer event, matching Flash's bubbling
        // path and allowing launcher-level input handlers to remain active.
        size_t delivered = target->dispatchEvent(event, arguments);
        if (stageObject && stageObject != target)
            delivered += stageObject->dispatchEvent(event, arguments);
        if (globalState && globalState != target && globalState != stageObject)
            delivered += globalState->dispatchEvent(event, arguments);
        return delivered;
    }
    if (fallbackTarget) {
        size_t delivered = fallbackTarget->dispatchEvent(event, arguments);
        if (stageObject && stageObject != fallbackTarget)
            delivered += stageObject->dispatchEvent(event, arguments);
        if (globalState && globalState != fallbackTarget && globalState != stageObject)
            delivered += globalState->dispatchEvent(event, arguments);
        return delivered;
    }
    // Pointer misses reach the stage/global listeners, but must not be fanned
    // back into invisible or mouse-disabled display targets.
    size_t delivered = globalState ? globalState->dispatchEvent(event, arguments) : 0;
    if (stageObject && stageObject != globalState)
        delivered += stageObject->dispatchEvent(event, arguments);
    return delivered;
}

bool Avm2Interpreter::focusNext(bool reverse) const {
    if (eventTargets.empty())
        return false;
    int current = -1;
    for (int i = 0; i < int(eventTargets.size()); ++i)
        if (eventTargets[size_t(i)] && avmTruthy(eventTargets[size_t(i)]->get("focused"))) {
            current = i;
            break;
        }
    const int count = int(eventTargets.size());
    for (int step = 1; step <= count; ++step) {
        int index = current < 0 ? (reverse ? count - step : step - 1)
                                : (current + (reverse ? -step : step) + count * 2) % count;
        const auto &candidate = eventTargets[size_t(index)];
        if (!candidate || !avmTruthy(candidate->get("tabEnabled")) ||
            !avmTruthy(candidate->get("visible")))
            continue;
        if (current >= 0 && eventTargets[size_t(current)]) {
            eventTargets[size_t(current)]->set("focused", false);
            eventTargets[size_t(current)]->dispatchEvent("focusOut");
        }
        candidate->set("focused", true);
        candidate->dispatchEvent("focusIn");
        return true;
    }
    return false;
}

void Avm2Interpreter::queueGlobalEvent(QString event, std::vector<double> arguments) const {
    if (event.isEmpty() || pendingEvents.size() >= 4096)
        return;
    pendingEvents.push_back({std::move(event), std::move(arguments)});
}

size_t Avm2Interpreter::drainQueuedEvents() const {
    auto events = std::move(pendingEvents);
    pendingEvents.clear();
    size_t delivered = 0;
    for (const auto &event : events)
        delivered += dispatchGlobalEvent(event.name, event.arguments);
    return delivered;
}

void Avm2Interpreter::advanceTimers(double seconds) const {
    if (seconds > 0.)
        elapsedSeconds += seconds;
    if (seconds > 0.)
        for (const auto &target : eventTargets)
            if (target && target->contains("position") && !avmTruthy(target->get("stopped")))
                target->set("position", avmNumber(target->get("position")) + seconds * 1000.);
    timers.advance(seconds);
    drainQueuedEvents();
}

void Avm2Interpreter::setSoundAssets(const QHash<uint16_t, qint64> &assets) const {
    soundAssets = assets;
}

void Avm2Interpreter::setSoundFormats(const QHash<uint16_t, QString> &formats) const {
    soundFormats = formats;
}

std::vector<SoundEvent> Avm2Interpreter::takeSoundEvents() const {
    std::vector<SoundEvent> events;
    events.reserve(soundEvents.size());
    while (!soundEvents.empty()) {
        events.push_back(std::move(soundEvents.front()));
        soundEvents.pop_front();
    }
    return events;
}

void Avm2Interpreter::setAssetRoot(QString root) const {
    assetRoot = std::move(root);
}

bool Avm2Interpreter::bootstrapDocumentClass(const QString &name) const {
    auto logger = Logger::global().scoped("avm2.bootstrap");
    if (name.isEmpty() || !globalState) {
        logger.info("document root unavailable: empty name or runtime state");
        return false;
    }
    auto value = globalState->get(name);
    if (std::holds_alternative<std::monostate>(value) && name.contains(".")) {
        auto qualified = name;
        value = globalState->get(qualified.replace('.', "::"));
    }
    const auto object = std::get_if<AvmObjectPtr>(&value);
    if (!object || !*object) {
        logger.info("document root class was not registered: " + name.toStdString());
        return false;
    }
    const auto constructorValue = (*object)->get("__construct");
    const auto constructor = std::get_if<AvmConstructor>(&constructorValue);
    if (!constructor) {
        logger.info("document root has no constructor: " + name.toStdString());
        return false;
    }
    documentClassBeingBootstrapped = name;
    AvmObjectPtr instance;
    try {
        instance = (*constructor)();
    } catch (...) {
        documentClassBeingBootstrapped.clear();
        throw;
    }
    documentClassBeingBootstrapped.clear();
    if (!instance) {
        logger.info("document root constructor returned no instance: " + name.toStdString());
        return false;
    }
    // A document class is the display-list root in Flash. Attach it to the
    // native Stage object before dispatching startup input/events so parent
    // bubbling and hit testing see the same ownership relationship as the
    // decoded timeline.
    globalState->set("root", instance);
    eventTargets.push_back(std::move(instance));
    const auto root = std::get<AvmObjectPtr>(globalState->get("root"));
    if (stageObject && stageObject != root &&
        std::holds_alternative<std::monostate>(root->get("parent")))
        stageObject->addChild(root);
    logger.debug("document root listeners=" + root->eventListenerNames().join(", ").toStdString() +
                 " targets=" + std::to_string(eventTargets.size()));
    logger.info("document root bootstrapped: " + name.toStdString());
    return true;
}

AvmObjectPtr Avm2Interpreter::instantiateClass(const QString &name) const {
    if (name.isEmpty() || !globalState)
        return {};
    auto value = globalState->get(name);
    if (std::holds_alternative<std::monostate>(value) && name.contains("."))
        value = globalState->get(QString(name).replace('.', "::"));
    // ABC classes are normally exposed as an object carrying __construct,
    // while a few producer runtimes publish the constructor directly. Keep
    // both forms usable by the same class-binding path.
    if (const auto constructor = std::get_if<AvmConstructor>(&value))
        return (*constructor)();
    const auto object = std::get_if<AvmObjectPtr>(&value);
    if (!object || !*object)
        return {};
    const auto constructorValue = (*object)->get("__construct");
    const auto constructor = std::get_if<AvmConstructor>(&constructorValue);
    if (!constructor)
        return {};
    return (*constructor)();
}

bool Avm2Interpreter::executeTimelineFrame(const AvmObjectPtr &instance, uint64_t frame) const {
    if (!instance)
        return true;
    const auto key = QString::number(frame);
    if (avmString(instance->get("__lastFrameScript")) == key)
        return true;
    // Record frame entry even when it has no callback, so returning to an
    // earlier scripted frame executes it again. Mark before calling to bound
    // recursive navigation back into the same frame.
    instance->set("__lastFrameScript", key);
    const auto tableValue = instance->get("__frameScripts");
    const auto table = std::get_if<AvmObjectPtr>(&tableValue);
    if (!table || !*table || !(*table)->contains(key))
        return true;
    try {
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("avm2.timeline").debug(
                "frame entry instance=" +
                std::to_string(avmNumber(instance->get("characterId"))) +
                " frame=" + std::to_string(frame));
        avmCall((*table)->get(key), {});
        return true;
    } catch (const std::exception &error) {
        instance->set("playing", false);
        Logger::global().scoped("avm2.timeline").warn(
            "frame script " + key.toStdString() + " failed: " + error.what());
        return false;
    }
}

bool Avm2Interpreter::initializeInstance(const AvmObjectPtr &instance) const {
    if (!instance || !instance->type())
        return false;
    const auto initializer = instance->type()->metadata().instanceInitializer;
    const auto body = std::find_if(abc.bodies.cbegin(), abc.bodies.cend(),
                                   [initializer](const Body &candidate) {
                                       return candidate.method == initializer;
                                   });
    if (body == abc.bodies.cend())
        return false;
    try {
        run(*body, {}, instance);
        return true;
    } catch (const std::exception &error) {
        Logger::global().scoped("avm2.bootstrap").debug(
            "late instance initializer " + instance->type()->metadata().name.toStdString() +
            " (" + std::to_string(initializer) + ") failed: " + error.what());
        return false;
    }
}

QJsonObject Avm2Interpreter::snapshot() const {
    QJsonObject result;
    result.insert("runtime", true);
    result.insert("elapsedSeconds", elapsedSeconds);
    result.insert("randomState", QString::number(randomState));
    if (requestedFrame)
        result.insert("requestedFrame", double(*requestedFrame));
    result.insert("timers", timers.snapshot());
    QJsonArray events;
    for (const auto &event : pendingEvents) {
        QJsonArray args;
        for (const auto value : event.arguments)
            args.append(value);
        events.append(QJsonObject{{"name", event.name}, {"arguments", args}});
    }
    result.insert("pendingEvents", events);
    result.insert("global", globalState ? globalState->snapshot() : QJsonObject{});
    QJsonArray targets;
    for (const auto &target : eventTargets)
        targets.append(target ? target->snapshot() : QJsonObject{});
    result.insert("eventTargets", targets);
    QJsonArray nested;
    qint64 nestedBytes = 0;
    for (int i = 0; i < nestedMovies.size() && i < nestedMoviePayloads.size(); ++i) {
        const auto &payload = nestedMoviePayloads[i];
        if (payload.size() > 1024 * 1024 || nestedBytes + payload.size() > 2 * 1024 * 1024)
            continue;
        QJsonObject childState{{"source", nestedMovies[i] ? nestedMovies[i]->path : QString()},
                               {"payload", QString::fromLatin1(payload.toBase64())}};
        if (i < nestedRuntimes.size()) {
            QJsonArray runtimes;
            for (const auto &runtime : nestedRuntimes[i])
                if (runtime)
                    runtimes.append(runtime->snapshot());
            childState.insert("runtimes", runtimes);
        }
        nested.append(std::move(childState));
        nestedBytes += payload.size();
    }
    result.insert("nestedMovies", nested);
    return result;
}

QByteArray Avm2Interpreter::stateDigest() const {
    const auto encoded = QJsonDocument(debugScalarState()).toJson(QJsonDocument::Compact);
    return QCryptographicHash::hash(encoded, QCryptographicHash::Sha256).toHex();
}

QJsonObject Avm2Interpreter::debugScalarState() const {
    QJsonObject result;
    if (globalState) {
        const auto state = globalState->debugScalarState(4096);
        for (auto it = state.begin(); it != state.end(); ++it)
            result.insert(QStringLiteral("global.") + it.key(), it.value());
    }
    std::function<void(const AvmObjectPtr &, const QString &, int)> collect;
    collect = [&](const AvmObjectPtr &object, const QString &prefix, int depth) {
        if (!object || depth > 3)
            return;
        const auto state = object->debugScalarState();
        for (auto it = state.begin(); it != state.end(); ++it)
            result.insert(prefix + it.key(), it.value());
        if (depth == 3)
            return;
        const auto count = std::min<size_t>(object->childCount(), 64);
        for (size_t i = 0; i < count; ++i)
            collect(object->childAt(i), prefix + QString("child%1.").arg(i), depth + 1);
    };
    for (int i = 0; i < eventTargets.size(); ++i)
        collect(eventTargets[i], QString("target%1.").arg(i), 0);
    result.insert("_eventTargets", int(eventTargets.size()));
    result.insert("_nestedMovies", int(nestedMovies.size()));
    return result;
}

void Avm2Interpreter::restoreSnapshot(const QJsonObject &snapshot) const {
    if (!globalState)
        return;
    if (snapshot.value("runtime").toBool()) {
        elapsedSeconds = std::max(0., snapshot.value("elapsedSeconds").toDouble());
        bool randomOk = false;
        const auto restoredRandom = snapshot.value("randomState").toString().toULongLong(&randomOk);
        if (randomOk)
            randomState = restoredRandom;
        if (snapshot.contains("requestedFrame"))
            requestedFrame = uint64_t(std::max(0., snapshot.value("requestedFrame").toDouble()));
        else
            requestedFrame.reset();
        timers.restoreSnapshot(snapshot.value("timers").toArray());
        pendingEvents.clear();
        for (const auto &value : snapshot.value("pendingEvents").toArray()) {
            const auto object = value.toObject();
            const auto name = object.value("name").toString();
            if (name.isEmpty() || pendingEvents.size() >= 4096)
                continue;
            std::vector<double> arguments;
            for (const auto argument : object.value("arguments").toArray())
                arguments.push_back(argument.toDouble());
            pendingEvents.push_back({name, std::move(arguments)});
        }
        globalState->restoreSnapshot(snapshot.value("global").toObject());
        const auto targets = snapshot.value("eventTargets").toArray();
        for (int i = 0; i < targets.size() && i < int(eventTargets.size()); ++i)
            if (eventTargets[size_t(i)])
                eventTargets[size_t(i)]->restoreSnapshot(targets[i].toObject());
        QVector<AvmObjectPtr> restoredContents;
        for (const auto &target : eventTargets) {
            if (!target)
                continue;
            const auto contentValue = target->get("content");
            const auto content = std::get_if<AvmObjectPtr>(&contentValue);
            if (content && *content && !eventTargets.contains(*content))
                restoredContents.push_back(*content);
        }
        for (const auto &content : restoredContents)
            eventTargets.push_back(content);
        nestedMovies.clear();
        nestedMoviePayloads.clear();
        nestedRuntimes.clear();
        nestedFrameTicks.clear();
        for (const auto &value : snapshot.value("nestedMovies").toArray()) {
            const auto object = value.toObject();
            const auto payload = QByteArray::fromBase64(object.value("payload").toString().toLatin1());
            if (payload.isEmpty() || payload.size() > 1024 * 1024)
                continue;
            try {
                auto nested = Movie::loadBytes(payload, object.value("source").toString());
                nestedMoviePayloads.push_back(payload);
                auto nestedPtr = std::shared_ptr<Movie>(nested.release());
                nestedMovies.push_back(nestedPtr);
                QVector<std::shared_ptr<Avm2Interpreter>> childRuntimes;
                for (const auto &childAbc : nestedPtr->abc) {
                    auto childRuntime = std::make_shared<Avm2Interpreter>(childAbc);
                    childRuntime->setInstructionMetricsEnabled(instructionMetricsEnabled);
                    if (!childAbc.bodies.empty()) {
                        try {
                            childRuntime->run(childAbc.bodies.front(), {}, {}, 100000);
                        } catch (const std::exception &e) {
                            Logger::global().scoped("avm2.nested").warn(
                                "child restore startup deferred: " + std::string(e.what()));
                        }
                    }
                    childRuntimes.push_back(std::move(childRuntime));
                }
                const auto runtimeSnapshots = object.value("runtimes").toArray();
                for (int i = 0; i < runtimeSnapshots.size() && i < childRuntimes.size(); ++i)
                    if (childRuntimes[i])
                        childRuntimes[i]->restoreSnapshot(runtimeSnapshots[i].toObject());
                nestedRuntimes.push_back(std::move(childRuntimes));
                nestedFrameTicks.push_back(std::numeric_limits<uint64_t>::max());
            } catch (...) {
                Logger::global().scoped("loader").warn("nested Movie restore failed");
            }
        }
    } else {
        globalState->restoreSnapshot(snapshot);
    }
}

AvmValue Avm2Interpreter::globalProperty(const QString &name) const {
    return globalState ? globalState->get(name) : AvmValue(std::monostate{});
}

void Avm2Interpreter::advanceNestedTimelines(uint64_t tick) const {
    auto logger = Logger::global().scoped("avm2.nested");
    for (int index = 0; index < nestedMovies.size(); ++index) {
        const auto &movie = nestedMovies[index];
        if (!movie || movie->timeline.frames.empty())
            continue;
        const auto frame = tick % movie->timeline.frames.size();
        if (index >= nestedFrameTicks.size())
            nestedFrameTicks.resize(index + 1, std::numeric_limits<uint64_t>::max());
        if (nestedFrameTicks[index] == frame)
            continue;
        nestedFrameTicks[index] = frame;
        if (index < nestedRuntimes.size())
            for (const auto &runtime : nestedRuntimes[index])
                if (runtime)
                    runtime->dispatchGlobalEvent("enterFrame", {double(frame)});
        for (const auto &target : eventTargets)
            if (target && int(avmNumber(target->get("nestedMovieIndex"))) == index)
                target->dispatchEvent("enterFrame", {double(frame)});
        const auto scripts = movie->frameScriptsAt(frame);
        if (!scripts.isEmpty()) {
            logger.debug("nested frame scripts observed: child=" + std::to_string(index) +
                         " frame=" + std::to_string(frame) +
                         " count=" + std::to_string(scripts.size()));
            if (index < nestedRuntimes.size())
                for (const auto &runtime : nestedRuntimes[index])
                    if (runtime)
                        runtime->dispatchGlobalEvent("frameScript", {double(frame),
                                                                       double(scripts.size())});
            executeNestedFrameScripts(size_t(index), frame);
        }
    }
}

bool Avm2Interpreter::executeNestedFrameScripts(size_t index, uint64_t frame) const {
    auto logger = Logger::global().scoped("avm1.nested");
    if (index >= size_t(nestedMovies.size()) || !nestedMovies[int(index)])
        return false;
    const auto scripts = nestedMovies[int(index)]->frameScriptsAt(frame);
    QHash<QString, AvmValue> globals;
    for (const auto &bytes : scripts) {
        std::shared_ptr<const Avm1Program> program;
        try {
            program = nestedMovies[int(index)]->avm1Program(
                bytes, nestedMovies[int(index)]->swf.version);
        } catch (const std::exception &e) {
            logger.warn(std::string("nested action decode failed: ") + e.what());
            return false;
        }
        const auto &records = program->instructions;
        qsizetype pc = 0;
        std::vector<AvmValue> stack;
        std::vector<AvmValue> registers(256);
        std::vector<AvmValue> constantPool;
        QString targetPath;
        const auto pop = [&]() -> AvmValue {
            if (stack.empty())
                throw std::runtime_error("nested AVM1 stack underflow");
            auto value = std::move(stack.back());
            stack.pop_back();
            return value;
        };
        const auto branch = [&records, &pc](const ActionRecord &record) {
            size_t resolvedIndex = 0;
            const auto resolved = applyVmBranchTarget(
                record.vmInstruction, size_t(records.size()), resolvedIndex);
            if (resolved == VmBranchResult::Taken) {
                pc = qsizetype(resolvedIndex);
                return;
            }
            if (resolved == VmBranchResult::End) {
                pc = qsizetype(resolvedIndex);
                return;
            }
            if (resolved == VmBranchResult::Invalid)
                throw std::runtime_error("nested AVM1 branch target outside action block");
            if (record.payload.size() != 2)
                throw std::runtime_error("nested AVM1 malformed branch");
            switch (record.vmInstruction.branchTarget) {
            case VmBranchTarget::Instruction:
                throw std::runtime_error("nested AVM1 branch target outside action block");
            case VmBranchTarget::End:
            case VmBranchTarget::Invalid:
            case VmBranchTarget::BeforeStart:
                throw std::runtime_error("nested AVM1 branch target outside action block");
            case VmBranchTarget::None:
                break;
            }
            const auto offset = int16_t(uint16_t(uint8_t(record.payload[0])) |
                                        (uint16_t(uint8_t(record.payload[1])) << 8));
            const auto target = int64_t(record.offset) + 3 + record.payload.size() + offset;
            const auto targetIt = std::find_if(records.cbegin(), records.cend(),
                                               [target](const ActionRecord &candidate) {
                                                   return candidate.offset == target;
                                               });
            if (targetIt == records.cend())
                throw std::runtime_error("nested AVM1 branch target outside action block");
            pc = targetIt - records.cbegin();
        };
        try {
            while (pc < records.size()) {
                const auto &record = records[pc];
                if (record.validation != Avm1RecordValidation::Valid) {
                    switch (record.validation) {
                    case Avm1RecordValidation::UnknownAction:
                        throw std::runtime_error(
                            "unknown nested AVM1 action for its SWF profile");
                    case Avm1RecordValidation::Unavailable:
                        throw std::runtime_error(
                            "nested AVM1 action is unavailable in its SWF version");
                    case Avm1RecordValidation::InvalidOperands:
                        throw std::runtime_error("nested AVM1 action has invalid operands");
                    case Avm1RecordValidation::Unchecked:
                        if (record.schemaApplied && !record.schemaDefined)
                            throw std::runtime_error(
                                "unknown nested AVM1 action for its SWF profile");
                        if (record.schemaDefined && !record.available)
                            throw std::runtime_error(
                                "nested AVM1 action is unavailable in its SWF version");
                        if (record.schemaDefined && !record.operandsValid)
                            throw std::runtime_error(
                                "nested AVM1 action has invalid operands");
                        break;
                    case Avm1RecordValidation::Valid:
                        break;
                    }
                }
                if (record.vmInstruction.opcode == VmOpcode::ReturnValue)
                    return false;
                if (record.vmInstruction.opcode != VmOpcode::SourceSpecific) {
                    bool invalidRegister = false;
                    bool malformedBranch = false;
                    const auto vmResult = executeVmInstruction(
                        record.vmInstruction, stack,
                        [&registers, &invalidRegister](uint16_t registerIndex)
                            -> std::optional<AvmValue> {
                            if (registerIndex >= registers.size()) {
                                invalidRegister = true;
                                return std::nullopt;
                            }
                            return registers[registerIndex];
                        },
                        [&constantPool](uint16_t constantIndex)
                            -> std::optional<AvmValue> {
                            if (size_t(constantIndex) >= constantPool.size())
                                return std::nullopt;
                            return constantPool[constantIndex];
                        },
                        [&branch, &record](const VmInstruction &) {
                            branch(record);
                            return true;
                        },
                        [&](const VmInstruction &) -> std::optional<bool> {
                            if (record.payload.size() != 2) {
                                malformedBranch = true;
                                return std::nullopt;
                            }
                            return avm1ConditionTruthy(pop(), record.swfVersion);
                        },
                        [](VmOpcode) {
                            throw std::runtime_error("nested AVM1 stack underflow");
                        },
                        [&](const VmInstruction &instruction) {
                            if (!avm1vm::executeValueOperation(
                                    instruction, stack, pop,
                                    [](const AvmObjectPtr &object) {
                                        return object && object->contains("characterId");
                                    }))
                                throw std::runtime_error(
                                    "unsupported lowered nested AVM1 value action");
                            return true;
                        },
                        [&](const VmInstruction &instruction) {
                            switch (instruction.opcode) {
                            case VmOpcode::AudioOperation:
                                if (instruction.sourceOpcode != 0x09)
                                    return false;
                                soundEvents.push_back(makeSoundEvent(
                                    QStringLiteral("stopAll"), 0, 0., 1., 0.));
                                return true;
                            case VmOpcode::RandomNumberOperation:
                                throw std::runtime_error(
                                    "unsupported nested frame action " +
                                    std::to_string(instruction.sourceOpcode));
                            case VmOpcode::TraceOperation:
                                logger.info(avmString(pop()).toStdString());
                                return true;
                            case VmOpcode::NavigationOperation:
                                switch (instruction.sourceOpcode) {
                                case 0x20:
                                    return executeVmNavigationOperand(
                                        instruction, pop,
                                        [&](const VmInstruction &, AvmValue target) {
                                            targetPath = avmString(target);
                                            logger.debug(
                                                "nested SetTarget2 scope: " +
                                                targetPath.toStdString());
                                        });
                                case 0x81:
                                    frame = instruction.immediate;
                                    return true;
                                case 0x8c: {
                                    if (instruction.operands.empty())
                                        return false;
                                    const auto label = std::get_if<QString>(
                                        &instruction.operands.front().literal);
                                    if (!label)
                                        return false;
                                    if (!label->isEmpty()) {
                                        if (const auto destination =
                                                nestedMovies[int(index)]->frameIndexForLabel(
                                                    *label)) {
                                            frame = *destination;
                                            logger.debug(
                                                "nested gotoLabel resolved: " +
                                                label->toStdString());
                                        } else {
                                            logger.debug(
                                                "nested gotoLabel unresolved: " +
                                                label->toStdString());
                                        }
                                    }
                                    return true;
                                }
                                case 0x8b:
                                    if (instruction.operands.empty())
                                        return false;
                                    if (const auto target = std::get_if<QString>(
                                            &instruction.operands.front().literal))
                                        targetPath = *target;
                                    else
                                        return false;
                                    logger.debug("nested SetTarget scope: " +
                                                 targetPath.toStdString());
                                    return true;
                                default:
                                    return false;
                                }
                            case VmOpcode::TimelineOperation:
                                switch (instruction.sourceOpcode) {
                                case 0x04:
                                    ++frame;
                                    return true;
                                case 0x05:
                                    frame = frame ? frame - 1 : 0;
                                    return true;
                                case 0x06:
                                case 0x07:
                                    return true;
                                default:
                                    return false;
                                }
                            case VmOpcode::StoreRegister:
                                if (avm1vm::executeRegisterOperation(
                                        instruction, stack, registers))
                                    return true;
                                throw std::runtime_error(
                                    "nested AVM1 register store");
                            case VmOpcode::LoadConstantPool:
                                return avm1vm::executeConstantPoolOperation(
                                    instruction, constantPool);
                            case VmOpcode::GetMember:
                            case VmOpcode::SetMember:
                                return avm1vm::executeMemberOperation(
                                    instruction, stack, pop,
                                    [](AvmValue target, const QString &name) {
                                        if (const auto object =
                                                std::get_if<AvmObjectPtr>(&target);
                                            object && *object)
                                            return (*object)->get(name);
                                        return AvmValue(std::monostate{});
                                    },
                                    [](AvmValue target, const QString &name,
                                       AvmValue value) {
                                        if (const auto object =
                                                std::get_if<AvmObjectPtr>(&target);
                                            object && *object)
                                            (*object)->set(name, std::move(value));
                                    });
                            case VmOpcode::LoadVariable:
                            case VmOpcode::StoreVariable:
                                return avm1vm::executeVariableOperation(
                                    instruction, stack, pop,
                                    [&](const QString &name) {
                                        return globals.value(name);
                                    },
                                    [&](const QString &name,
                                        const AvmValue &value) {
                                        globals.insert(name, value);
                                    });
                            case VmOpcode::InitArray:
                            case VmOpcode::InitObject:
                                return avm1vm::executeLiteralInitializer(
                                    instruction, stack, pop,
                                    [](AvmValue countValue)
                                        -> std::optional<uint32_t> {
                                        const auto value = avmNumber(countValue);
                                        if (!std::isfinite(value) || value < 0. ||
                                            value > 4096.)
                                            return std::nullopt;
                                        return uint32_t(std::trunc(value));
                                    },
                                    [] {
                                        throw std::runtime_error(
                                            "nested AVM1 literal initializer stack underflow");
                                    },
                                    [](const VmInstruction &) {
                                        return std::make_shared<AvmObject>();
                                    },
                                    [](const AvmObjectPtr &object, uint32_t index,
                                       AvmValue value) {
                                        object->set(QString::number(index),
                                                   std::move(value));
                                    },
                                    [](const AvmObjectPtr &object, uint32_t,
                                       AvmValue name, AvmValue value) {
                                        object->set(avmString(name), std::move(value));
                                    },
                                    [](AvmObjectPtr object, uint32_t count,
                                       bool isArray) {
                                        if (isArray)
                                            object->set(QStringLiteral("length"),
                                                       double(count));
                                        return AvmValue(std::move(object));
                                    });
                            default:
                                return false;
                            }
                        });
                    switch (vmResult) {
                    case VmExecutionResult::Executed:
                        ++pc;
                        continue;
                    case VmExecutionResult::ControlFlow:
                        continue;
                    case VmExecutionResult::ReturnedValue:
                    case VmExecutionResult::ReturnedVoid:
                        return false;
                    case VmExecutionResult::Failed:
                        if (malformedBranch)
                            throw std::runtime_error("nested AVM1 malformed branch");
                        throw std::runtime_error(
                            invalidRegister ? "nested AVM1 register operand"
                                            : "nested AVM1 constant pool operand");
                    case VmExecutionResult::SourceSpecific:
                        break;
                    }
                }
                switch (record.opcode) {
                case 0x01: break;
                case 0x04: ++frame; break;
                case 0x05: frame = frame ? frame - 1 : 0; break;
                case 0x06: break; // child playback is driven by the parent tick
                case 0x07: break; // child pause is represented by its timeline state
                case 0x1c: stack.push_back(globals.value(avmString(pop()))); break;
                case 0x1d: { const auto value = pop(); globals.insert(avmString(pop()), value); break; }
                case 0x87:
                    if (record.payload.size() != 1 || stack.empty()) throw std::runtime_error("nested AVM1 register store");
                    registers[uint8_t(record.payload[0])] = stack.back();
                    break;
                case 0x88: {
                    if (record.payload.size() < 2)
                        throw std::runtime_error("nested AVM1 constant pool header");
                    const auto count = uint16_t(uint8_t(record.payload[0])) |
                                       (uint16_t(uint8_t(record.payload[1])) << 8);
                    qsizetype position = 2;
                    std::vector<AvmValue> nextPool;
                    nextPool.reserve(count);
                    const auto isMarker = [](uint8_t marker) {
                        return marker == 0 || marker == 2 || marker == 5 || marker == 6 || marker == 8 || marker == 9;
                    };
                    bool typed = true;
                    bool sawDouble = false;
                    for (uint16_t item = 0; item < count && typed; ++item) {
                        if (position >= record.payload.size() || !isMarker(uint8_t(record.payload[position]))) {
                            typed = false;
                            break;
                        }
                        if (uint8_t(record.payload[position]) == 0) {
                            if (position + 9 > record.payload.size()) {
                                typed = false;
                                break;
                            }
                            double value = 0.;
                            std::memcpy(&value, record.payload.constData() + position + 1, sizeof(double));
                            nextPool.push_back(AvmValue(value));
                            sawDouble = true;
                            position += 9;
                            continue;
                        }
                        const auto end = record.payload.indexOf('\0', position + 1);
                        if (end < 0) {
                            typed = false;
                            break;
                        }
                        nextPool.push_back(AvmValue(QString::fromUtf8(
                            record.payload.constData() + position + 1, end - position - 1)));
                        position = end + 1;
                    }
                    if (!(typed && sawDouble && position == record.payload.size())) {
                        // Legacy marker-less pool: every constant is a NUL-terminated string.
                        nextPool.clear();
                        position = 2;
                        for (uint16_t item = 0; item < count; ++item) {
                            const auto end = record.payload.indexOf('\0', position);
                            if (end < 0)
                                throw std::runtime_error("nested AVM1 constant pool string");
                            nextPool.push_back(AvmValue(QString::fromUtf8(
                                record.payload.constData() + position, end - position)));
                            position = end + 1;
                        }
                        if (position != record.payload.size())
                            throw std::runtime_error("nested AVM1 constant pool payload");
                    }
                    constantPool = std::move(nextPool);
                    break;
                }
                case 0x83: // getURL: remain offline and retain the requested URL for diagnostics
                    logger.debug("ignored nested offline GetURL action");
                    break;
                case 0x8b: { // setTarget: constrain the target to this child scope
                    if (!stack.empty())
                        targetPath = avmString(pop());
                    logger.debug("nested SetTarget scope: " + targetPath.toStdString());
                    break;
                }
                case 0x8c: { // gotoLabel: resolve labels within the child Movie only
                    const auto labelEnd = record.payload.indexOf('\0');
                    const auto label = QString::fromUtf8(record.payload.constData(),
                                                          labelEnd < 0 ? record.payload.size() : labelEnd);
                    if (!label.isEmpty()) {
                        if (const auto destination =
                                nestedMovies[int(index)]->frameIndexForLabel(label)) {
                            frame = *destination;
                            logger.debug("nested gotoLabel resolved: " + label.toStdString());
                        } else {
                            logger.debug("nested gotoLabel unresolved: " + label.toStdString());
                        }
                    }
                    break;
                }
                case 0x8a: // waitForFrame: child resources are already local and bounded
                case 0x8d: // waitForFrame2
                    logger.debug("satisfied nested offline WaitForFrame action");
                    break;
                case 0x89: break;
                default:
                    logger.debug("unsupported nested frame action " + std::to_string(record.opcode));
                    return false;
                }
                ++pc;
            }
        } catch (const std::exception &e) {
            logger.warn(std::string("nested frame action stopped: ") + e.what());
            return false;
        }
    }
    return true;
}

QVector<NestedMovieFrame> Avm2Interpreter::nestedMovieFrames(uint64_t tick, QSize size) const {
    QVector<NestedMovieFrame> frames;
    for (int i = 0; i < nestedMovies.size(); ++i) {
        const auto &nested = nestedMovies[i];
        if (!nested || size.isEmpty())
            continue;
        NestedMovieFrame frame;
        frame.image = nested->render(tick, size);
        for (const auto &target : eventTargets) {
            if (!target || int(avmNumber(target->get("nestedMovieIndex"))) != i)
                continue;
            frame.x = std::clamp(avmNumber(target->get("x")), -4. * size.width(), 4. * size.width());
            frame.y = std::clamp(avmNumber(target->get("y")), -4. * size.height(), 4. * size.height());
            frame.scaleX = std::clamp(avmNumber(target->get("scaleX")), .01, 16.);
            frame.scaleY = std::clamp(avmNumber(target->get("scaleY")), .01, 16.);
            frame.alpha = std::clamp(avmNumber(target->get("alpha")), 0., 1.);
            frame.depth = std::clamp(int(avmNumber(target->get("depth"))), -100000, 100000);
            const auto cw = std::max(0., avmNumber(target->get("clipWidth")));
            const auto ch = std::max(0., avmNumber(target->get("clipHeight")));
            if (cw > 0. && ch > 0.)
                frame.clip = QRectF(avmNumber(target->get("clipX")), avmNumber(target->get("clipY")),
                                    std::min(cw, 4. * size.width()),
                                    std::min(ch, 4. * size.height()));
            break;
        }
        frames.push_back(std::move(frame));
    }
    std::stable_sort(frames.begin(), frames.end(), [](const NestedMovieFrame &a,
                                                       const NestedMovieFrame &b) {
        return a.depth < b.depth;
    });
    return frames;
}

size_t Avm2Interpreter::dispatchNestedEvent(size_t index, const QString &event,
                                            const std::vector<double> &arguments) const {
    auto logger = Logger::global().scoped("avm2.nested");
    if (index >= size_t(nestedMovies.size()) || !nestedMovies[int(index)] || event.isEmpty()) {
        logger.warn("nested event rejected: unavailable child scope");
        return 0;
    }
    size_t delivered = 0;
    if (index < size_t(nestedRuntimes.size()))
        for (const auto &runtime : nestedRuntimes[int(index)])
            if (runtime)
                delivered += runtime->dispatchGlobalEvent(event, arguments);
    for (const auto &target : eventTargets) {
        if (!target || int(avmNumber(target->get("nestedMovieIndex"))) != int(index))
            continue;
        delivered += target->dispatchEvent(event, arguments);
        logger.info("nested event dispatched: child=" + std::to_string(index) +
                    " event=" + event.toStdString());
        return delivered;
    }
    logger.warn("nested event rejected: child target unavailable");
    return delivered;
}

QJsonObject Avm2Interpreter::nestedMovieProvenance(size_t index) const {
    if (index >= size_t(nestedMovies.size()) || !nestedMovies[int(index)])
        return {};
    const auto &movie = nestedMovies[int(index)];
    const QUrl sourceUrl(movie->path);
    const auto assetRoot = (sourceUrl.isValid() &&
                            (sourceUrl.scheme() == "http" || sourceUrl.scheme() == "https"))
                               ? sourceUrl.adjusted(QUrl::RemoveFilename).toString()
                               : QFileInfo(movie->path).absolutePath();
    return QJsonObject{{"index", int(index)},
                       {"source", movie->path},
                       {"sourceHash", QString::fromLatin1(movie->hash.toHex())},
                       {"assetRoot", assetRoot},
                       {"abcCount", int(movie->abc.size())},
                       {"runtimeCount", int(size_t(nestedRuntimes.size()) > index
                                                 ? nestedRuntimes[int(index)].size()
                                                 : 0)}};
}

AssetResolveResult Avm2Interpreter::resolveNestedAsset(size_t index, const QString &requested,
                                                      AssetResolveOptions options) const {
    if (index >= size_t(nestedMovies.size()) || !nestedMovies[int(index)])
        return {false, {}, {}, QStringLiteral("nested Movie index unavailable"), {}};
    const auto source = nestedMovies[int(index)]->path;
    const QUrl sourceUrl(source);
    options.enforceAssetRoot = true;
    if (sourceUrl.isValid() && (sourceUrl.scheme() == "http" || sourceUrl.scheme() == "https")) {
        const auto resolved = sourceUrl.resolved(QUrl(requested)).toString();
        return AssetResolver::resolve(resolved, {}, options);
    }
    return AssetResolver::resolve(requested, QFileInfo(source).absolutePath(), options);
}

} // namespace nsr
