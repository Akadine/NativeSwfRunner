#include "session_avm1_actions_helpers.h"

#include "avm1_vm_ops.h"
#include "avm2.h"
#include "logger.h"
#include "reader.h"
#include "avm_session.h"
#include "avm_session_helpers.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <stdexcept>


namespace nsr {

namespace {

/** @brief Built-in display properties are separate from script variables. */
int avm1DisplayIndex(const AvmObjectPtr &object, const QString &name) {
    if (!object || (!name.startsWith(QLatin1Char('_')) &&
                    name.compare(QStringLiteral("focusrect"), Qt::CaseInsensitive) != 0) ||
        !object->contains("__timelineTargetPath"))
        return -1;
    static const QStringList names = {
        "_x", "_y", "_xscale", "_yscale", "_currentframe", "_totalframes", "_alpha",
        "_visible", "_width", "_height", "_rotation", "_target", "_framesloaded",
        "_name", "_droptarget", "_url", "_highquality", "_focusrect", "_soundbuftime",
        "_quality", "_xmouse", "_ymouse"};
    const auto normalized = name.startsWith(QLatin1Char('_'))
                                ? name.toLower()
                                : QLatin1Char('_') + name.toLower();
    return names.indexOf(normalized);
}

QString avm1ExistingKey(const QHash<QString, AvmValue> &values,
                        const QString &name, bool caseSensitive) {
    if (values.contains(name) || caseSensitive)
        return name;
    for (auto it = values.cbegin(); it != values.cend(); ++it)
        if (it.key().compare(name, Qt::CaseInsensitive) == 0)
            return it.key();
    return name;
}

QString avm1ExistingKey(const AvmObjectPtr &object, const QString &name,
                        bool caseSensitive) {
    if (const auto key = avm1VariableKey(object, name, caseSensitive); key != name)
        return key;
    if (!object || object->contains(name) || caseSensitive)
        return name;
    for (const auto &key : object->propertyNames())
        if (key.compare(name, Qt::CaseInsensitive) == 0)
            return key;
    return name;
}

double avm1FocusRectFlag(const AvmValue &value) {
    if (const auto boolean = std::get_if<bool>(&value))
        return *boolean ? 1. : 0.;
    if (const auto number = std::get_if<double>(&value))
        return *number == 0. ? 0. : 1.;
    if (const auto string = std::get_if<QString>(&value)) {
        const auto normalized = string->trimmed().toLower();
        return normalized == QStringLiteral("0") ||
                       normalized == QStringLiteral("false")
                   ? 0.
                   : 1.;
    }
    return 0.;
}

} // namespace


VmExecutionResult AvmSession::executeAvm1VmInstruction(
    const VmInstruction &instruction, const ActionRecord &record,
    const QByteArray &payload, uint8_t opcode, uint32_t currentOffset,
    const AvmObjectPtr &baseExecutionTarget,
    const QVector<ActionRecord> &records, qsizetype &index,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool) {
    const auto currentOpcode = opcode;
    const auto pop = [this, &stack, opcode, currentOffset]() {
        return avm1_action_helpers::popAvm1StackValue(
            stack, opcode, currentOffset, movie.get());
    };
    const auto branch = [&records, &index](const ActionRecord &action) {
        return avm1_action_helpers::applyAvm1ActionBranch(records, index, action);
    };
    return executeVmInstruction(
            instruction, stack,
            [&registers](uint16_t registerIndex) -> std::optional<AvmValue> {
                if (registerIndex >= registers.size())
                    return std::nullopt;
                return registers[registerIndex];
            },
            [&constantPool](uint16_t constantIndex) -> std::optional<AvmValue> {
                if (size_t(constantIndex) >= constantPool.size())
                    return std::nullopt;
                return AvmValue(constantPool[constantIndex]);
            },
            [&branch, &record](const VmInstruction &) { return branch(record); },
            [&](const VmInstruction &) -> std::optional<bool> {
                if (payload.size() != 2)
                    return std::nullopt;
                const auto conditionValue = pop();
                const auto condition = avm1ConditionTruthy(
                    conditionValue, record.swfVersion);
                if (qEnvironmentVariableIsSet(
                        "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                    avm1CurrentActionIsRoot && currentOffset < 600)
                    Logger::global().scoped("avm1.level.branch").debug(
                        "offset=" + std::to_string(currentOffset) +
                        " value=" + avmString(conditionValue).toStdString() +
                        " truthy=" + std::to_string(condition ? 1 : 0));
                return condition;
            },
            [&](VmOpcode operation) {
                if (operation == VmOpcode::Swap && opcode == 0x4d)
                    throw std::runtime_error("AVM1 StackSwap needs two stack values");
                throw std::runtime_error(
                    "AVM1 stack underflow at action 0x" +
                    QString::number(currentOpcode, 16).toStdString() + " offset " +
                    std::to_string(currentOffset) + " in " +
                    (movie ? movie->path.toStdString() : std::string("no movie")));
            },
            [&](const VmInstruction &instruction) {
                if (!avm1vm::executeValueOperation(
                        instruction, stack, pop,
                        [](const AvmObjectPtr &object) {
                            return object &&
                                   object->contains("__timelineTargetPath") &&
                                   !avmTruthy(object->get("__avm1BareObject"));
                        }))
                    throw std::runtime_error("unsupported lowered AVM1 value action");
                return true;
            },
            [&](const VmInstruction &runtimeInstruction) {
                return executeAvm1VmRuntimeOperation(
                    runtimeInstruction, payload, currentOffset,
                    baseExecutionTarget, stack, registers, constantPool, pop);
            });

}

bool AvmSession::executeAvm1VmRuntimeOperation(
    const VmInstruction &instruction, const QByteArray &payload,
    uint32_t currentOffset, const AvmObjectPtr &baseExecutionTarget,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool,
    const std::function<AvmValue()> &pop) {
    const auto rootNavigation = [this](const AvmValue &frameValue,
                                       const std::vector<AvmValue> &arguments,
                                       bool play) {
        return navigateAvm1Root(frameValue, arguments, play);
    };
    const auto childNavigation = [this, &baseExecutionTarget](
                                    const AvmObjectPtr &target,
                                    const AvmValue &frameValue, bool play) {
        return navigateAvm1Child(target, frameValue, play,
                                 baseExecutionTarget);
    };
    const auto findAvm1TargetSession = [this](const AvmObjectPtr &object) {
        return this->findAvm1TargetSession(object);
    };
    const auto currentAvm1Target = [this] { return this->currentAvm1Target(); };
    const auto setAvm1Target = [this, &baseExecutionTarget](
                                   const AvmValue &target) {
        setAvm1ActionTarget(target, baseExecutionTarget);
    };
    switch (instruction.opcode) {
    case VmOpcode::AudioOperation:
    case VmOpcode::TraceOperation: {
        const auto result =
            avm1_action_helpers::executeAvm1AudioTraceRuntimeGroup(
                instruction, pop, timelineSoundEvents);
        return result == avm1_action_helpers::Avm1ActionGroupResult::Continue;
    }
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock: {
        const auto result =
            avm1_action_helpers::executeAvm1RandomClockRuntimeGroup(
                instruction, stack, pop,
                [this] { return avm1RandomDraw(); },
                [this] { return avm1ReadClockMilliseconds(); });
        return result == avm1_action_helpers::Avm1ActionGroupResult::Continue;
    }
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
        return executeAvm1WaitForFrameRuntimeGroup(
            instruction, payload, pop);
    case VmOpcode::OfflineRequest:
        return executeAvm1OfflineRequestRuntimeGroup(
            instruction, payload, pop);
    case VmOpcode::NavigationOperation:
        return executeAvm1NavigationRuntimeGroup(
            instruction, payload, pop,
            [&](const AvmValue &target) { setAvm1Target(target); },
            currentAvm1Target, rootNavigation, childNavigation);
    case VmOpcode::TimelineOperation:
        return executeAvm1TimelineRuntimeGroup(
            instruction, tick, currentAvm1Target,
            findAvm1TargetSession, rootNavigation, childNavigation);
    case VmOpcode::StoreRegister:
        return avm1vm::executeRegisterOperation(
            instruction, stack, registers);
    case VmOpcode::LoadConstantPool:
        return avm1vm::executeConstantPoolOperation(
            instruction, constantPool);
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
        return executeAvm1VmVariableOperation(
            instruction, stack, pop, currentOffset);
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
        return executeAvm1VmObjectOperation(
            instruction, stack, pop, currentOffset);
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
        return avm1_action_helpers::
            executeAvm1LiteralInitializerRuntimeGroup(
                instruction, stack, pop);
    default:
        return false;
    }
}

bool AvmSession::executeAvm1VmVariableOperation(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset) {
    const auto storeVariable = [this](const QString &name,
                                      const AvmValue &value) {
        storeAvm1Variable(name, value);
    };
    const auto readVariable = [this](const QString &name) {
        return readAvm1Variable(name);
    };
    const auto traceCollisionVariable = [](const QString &name) {
        return avm1_action_helpers::shouldTraceAvm1CollisionVariable(name);
    };
    const auto traceLevelVariable = [this, currentOffset](const QString &name) {
        return avm1_action_helpers::shouldTraceAvm1LevelVariable(
            name, avm1CurrentActionIsRoot, currentOffset);
    };
    const auto traceVarMatch = [](const QString &name) {
        return avm1_action_helpers::matchesAvm1TraceVariable(name);
    };
    switch (instruction.opcode) {
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
        return executeAvm1VariableRuntimeGroup(
            instruction, stack, pop, currentOffset,
            readVariable, storeVariable, traceCollisionVariable,
            traceLevelVariable, traceVarMatch);
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
        return executeAvm1VariableDefinitionRuntimeGroup(
            instruction, pop, storeVariable);
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
        return executeAvm1EnumerationRuntimeGroup(
            instruction, stack, pop, readVariable);
    default:
        return false;
    }
}

bool AvmSession::executeAvm1VmObjectOperation(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset) {
    const auto resolveTarget = [this, &instruction](
                                   const AvmValue &target,
                                   const AvmObjectPtr &contextTarget) {
        if (!std::holds_alternative<AvmObjectPtr>(target)) {
            const auto targetPath = avm1vm::legacyString(
                target, instruction.sourceVersion);
            return resolveAvm1TargetObject(targetPath, contextTarget);
        }
        return resolveAvm1TargetObject(target, contextTarget);
    };
    const auto getDisplayProperty = [this](const AvmObjectPtr &object,
                                           int propertyIndex) {
        return getAvm1DisplayProperty(object, propertyIndex);
    };
    const auto getMember = [this](const AvmValue &target,
                                  const QString &name) -> AvmValue {
        if (const auto object = std::get_if<AvmObjectPtr>(&target); object && *object) {
            const auto member = getAvm1Member(*object, name);
            const auto function = std::get_if<AvmCallablePtr>(&member);
            if (!function || !*function)
                return member;
            const auto boundFunction = *function;
            const auto boundReceiver = *object;
            return std::make_shared<AvmCallable>(
                [boundFunction, boundReceiver](const std::vector<AvmValue> &arguments) {
                    return boundFunction->call(boundReceiver, arguments);
                },
                AvmCallable::ConstructorCallback{},
                [boundFunction, boundReceiver](
                    const std::vector<AvmValue> &arguments,
                    const AvmObjectPtr &callTarget) -> AvmValue {
                    auto thisValue = boundReceiver;
                    if (boundReceiver->contains("__timelineTargetPath")) {
                        const auto actionTarget =
                            callTarget && callTarget->contains("__timelineTargetPath")
                                ? callTarget : boundReceiver;
                        thisValue = std::make_shared<AvmObject>();
                        thisValue->set("__avm1BareObject", true);
                        thisValue->set("__timelineTargetPath",
                                       boundReceiver->get("__timelineTargetPath"));
                        thisValue->set("__avm1CallFunctionTarget", actionTarget);
                    }
                    return boundFunction->call(thisValue, arguments);
                });
        }
        if (const auto callable = std::get_if<AvmCallablePtr>(&target);
            callable && *callable)
            return (*callable)->avm1Properties()->get(name);
        return std::monostate{};
    };
    const auto setMember = [this](const AvmValue &target,
                                  const QString &name,
                                  const AvmValue &value) {
        if (const auto object = std::get_if<AvmObjectPtr>(&target))
            setAvm1Member(*object, name, value);
    };
    switch (instruction.opcode) {
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
        return executeAvm1MemberRuntimeGroup(
            instruction, stack, pop, currentOffset, getMember, setMember);
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
        return executeAvm1DisplayPropertyRuntimeGroup(
            instruction, stack, pop, currentOffset, resolveTarget,
            getDisplayProperty);
    default:
        return false;
    }
}


AvmSession *AvmSession::findLoadedAvm1LevelSession(int levelId) {
    AvmSession *host = this;
    while (host->avm1ParentSession)
        host = host->avm1ParentSession;
    if (levelId == 0)
        return host;
    const auto level = host->avm1LoadedLevels.constFind(levelId);
    return level != host->avm1LoadedLevels.cend() && level->session
               ? level->session.get()
               : nullptr;
}

AvmSession *AvmSession::findAvm1TargetSession(const AvmObjectPtr &object) {
    if (!object)
        return nullptr;
    // In the common single-level player, normal timeline instances already carry
    // their authoritative instance key. Resolve that key through the reverse map
    // instead of scanning every live timeline object for each Play/Goto/Stop.
    // Keep the full search for loaded-level trees, detached objects, and special
    // AVM1 button-state clips so their existing ownership behavior is unchanged.
    if (!avm1ParentSession && avm1LoadedLevels.isEmpty()) {
        if (object == avm1Root) {
            if (metrics.enabled)
                ++metrics.targetSessionFastPathHits;
            return this;
        }
        const auto keyValue = object->get(QStringLiteral("__timelineInstanceKey"));
        if (const auto key = std::get_if<QString>(&keyValue);
            key && !key->isEmpty() && avm1TimelineInstances.value(*key) == object) {
            if (metrics.enabled)
                ++metrics.targetSessionFastPathHits;
            return this;
        }
    }
    if (metrics.enabled)
        ++metrics.targetSessionFallbackSearches;
    AvmSession *host = this;
    while (host->avm1ParentSession)
        host = host->avm1ParentSession;
    QSet<AvmSession *> visited;
    std::function<AvmSession *(AvmSession *)> find = [&](AvmSession *candidate) -> AvmSession * {
        if (!candidate || visited.contains(candidate))
            return nullptr;
        visited.insert(candidate);
        if (candidate->avm1Root == object)
            return candidate;
        for (auto it = candidate->avm1TimelineInstances.cbegin();
             it != candidate->avm1TimelineInstances.cend(); ++it)
            if (it.value() == object)
                return candidate;
        for (const auto &clone : candidate->avm1DynamicClones)
            if (clone.lock() == object)
                return candidate;
        for (auto it = candidate->avm1LoadedLevels.cbegin();
             it != candidate->avm1LoadedLevels.cend(); ++it) {
            if (it->levelObject == object)
                return it->session.get();
            if (it->session)
                if (auto *owner = find(it->session.get()))
                    return owner;
        }
        return nullptr;
    };
    return find(host);
}

AvmObjectPtr AvmSession::currentAvm1Target() {
    static const QRegularExpression levelPath(
        QStringLiteral("^_level([0-9]+)$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = levelPath.match(avm1TargetPath);
    if (match.hasMatch()) {
        bool ok = false;
        const auto levelId = match.captured(1).toInt(&ok);
        auto *level = ok ? findLoadedAvm1LevelSession(levelId) : nullptr;
        if (level && level->avm1Root)
            return level->avm1Root;
    }
    return avm1ExecutionTarget;
}

QPair<AvmObjectPtr, QString> AvmSession::resolveAvm1PathVariable(
    const QString &name) {
    // SWF 5 introduces dot-qualified variables alongside the original
    // colon syntax. SWF 4 keeps dots as literal variable-name characters.
    auto separator = name.lastIndexOf(QLatin1Char(':'));
    if (movie && movie->swf.version >= 5)
        separator = std::max(separator, name.lastIndexOf(QLatin1Char('.')));
    if (separator <= 0 || separator + 1 >= name.size())
        return {};
    const auto targetPath = name.left(separator);
    const auto context = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
    auto target = resolveAvm1TargetObject(targetPath, context);
    if (movie && movie->swf.version >= 5 &&
        targetPath.compare(QStringLiteral("this"), movie->swf.version >= 7
                           ? Qt::CaseSensitive : Qt::CaseInsensitive) == 0) {
        const auto receiver = readAvm1Variable(QStringLiteral("this"));
        if (const auto object = std::get_if<AvmObjectPtr>(&receiver))
            target = *object;
    }
    return target ? qMakePair(target, name.mid(separator + 1))
                  : QPair<AvmObjectPtr, QString>{};
}

QPair<AvmSession *, QString> AvmSession::resolveAvm1RootVariable(
    const QString &name) {
    if (name.startsWith(QStringLiteral("/:")))
        return {this, name.mid(2)};
    static const QString levelZeroPrefix = QStringLiteral("_level0/:");
    if (name.startsWith(levelZeroPrefix, Qt::CaseInsensitive))
        return {avm1ParentSession ? avm1ParentSession : this,
                name.mid(levelZeroPrefix.size())};
    return {nullptr, {}};
}

void AvmSession::storeAvm1Variable(const QString &name, const AvmValue &value) {
    const bool caseSensitive = !movie || movie->swf.version >= 7;
    const auto avm1RootScope = avm1TargetClipSession && avm1ParentSession
                                   ? avm1ParentSession->avm1Root
                                   : avm1Root;
    const auto [rootSession, rootProperty] = resolveAvm1RootVariable(name);
    if (rootSession && rootSession->avm1Root) {
        if (const auto index = avm1DisplayIndex(rootSession->avm1Root, rootProperty); index >= 0)
            return rootSession->setAvm1DisplayProperty(QString{}, double(index), value, rootSession->avm1Root, index);
        const bool rootCaseSensitive = !rootSession->movie ||
                                       rootSession->movie->swf.version >= 7;
        const auto key = avm1ExistingKey(rootSession->avm1Root, rootProperty,
                                         rootCaseSensitive);
        rootSession->avm1Root->setAvm1Property(key, value);
        rootSession->avm1RootVariableNames.insert(key);
        return;
    }
    const auto [pathTarget, pathProperty] = resolveAvm1PathVariable(name);
    if (pathTarget) {
        if (const auto index = avm1DisplayIndex(pathTarget, pathProperty); index >= 0)
            return setAvm1DisplayProperty(QString{}, double(index), value, pathTarget, index);
        const auto key = avm1ExistingKey(pathTarget, pathProperty, caseSensitive);
        pathTarget->setAvm1Property(key, value);
        if (pathTarget == avm1Root)
            avm1RootVariableNames.insert(key);
        return;
    }
    for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it) {
        const auto key = avm1ExistingKey(*it, name, caseSensitive);
        if (*it && (*it)->hasAvm1Property(key)) {
            (*it)->setAvm1Property(key, value);
            return;
        }
    }
    for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it) {
        const auto key = avm1ExistingKey(*it, name, caseSensitive);
        if (it->contains(key)) {
            it->insert(key, value);
            return;
        }
    }
    const auto target = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
    if (const auto index = avm1DisplayIndex(target, name); index >= 0)
        return setAvm1DisplayProperty(QString{}, double(index), value, target, index);
    if ((!movie || movie->swf.version >= 5 || !avm1LocalScopes.empty()) &&
        name.startsWith(QStringLiteral("_root."),
                        caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive) &&
        avm1RootScope) {
        const auto property = name.mid(6);
        if (const auto index = avm1DisplayIndex(avm1RootScope, property); index >= 0)
            return setAvm1DisplayProperty(QString{}, double(index), value, avm1RootScope, index);
        const auto key = avm1ExistingKey(avm1RootScope, property, caseSensitive);
        avm1RootScope->setAvm1Property(key, value);
        const auto variableOwner = avm1TargetClipSession && avm1ParentSession
                                       ? avm1ParentSession
                                       : this;
        variableOwner->avm1RootVariableNames.insert(key);
    } else if (avm1ExecutionTarget && avm1ExecutionTarget != avm1Root) {
        avm1ExecutionTarget->setAvm1Property(
            avm1ExistingKey(avm1ExecutionTarget, name, caseSensitive), value);
    } else {
        if (avm1Root) {
            const auto key = avm1ExistingKey(avm1Root, name, caseSensitive);
            avm1Root->setAvm1Property(key, value);
            avm1RootVariableNames.insert(key);
        } else {
            avm1Globals.insert(avm1ExistingKey(avm1Globals, name, caseSensitive),
                               value);
        }
    }
}

AvmValue AvmSession::readAvm1Variable(const QString &name) {
    const bool caseSensitive = !movie || movie->swf.version >= 7;
    const bool legacyPaths = movie && movie->swf.version < 5 && avm1LocalScopes.empty();
    const auto avm1RootScope = avm1TargetClipSession && avm1ParentSession
                                   ? avm1ParentSession->avm1Root
                                   : avm1Root;
    const auto version = movie ? movie->swf.version : uint8_t(6);
    const auto readSlot = [legacyPaths, version](const AvmObjectPtr &object, const QString &key) {
        if (!object->avm1PropertyVisible(key, version))
            return AvmValue(std::monostate{});
        const auto value = object->getAvm1Property(key);
        // SWF 4 can address placed clips by target path, but their instance
        // names become implicit variables only in SWF 5. Preserve real
        // script variables even when they shadow a display-list name.
        if (legacyPaths) {
            if (const auto child = std::get_if<AvmObjectPtr>(&value); child && *child &&
                (*child)->contains("__timelineTargetPath") &&
                avmString((*child)->get("name")).compare(key, Qt::CaseInsensitive) == 0)
                return AvmValue(std::monostate{});
        }
        return value;
    };
    const auto [rootSession, rootProperty] = resolveAvm1RootVariable(name);
    if (rootSession && rootSession->avm1Root) {
        if (const auto index = avm1DisplayIndex(rootSession->avm1Root, rootProperty); index >= 0)
            return rootSession->getAvm1DisplayProperty(rootSession->avm1Root, index);
        return readSlot(rootSession->avm1Root, avm1ExistingKey(
            rootSession->avm1Root, rootProperty,
            !rootSession->movie || rootSession->movie->swf.version >= 7));
    }
    const auto [pathTarget, pathProperty] = resolveAvm1PathVariable(name);
    if (pathTarget) {
        if (const auto index = avm1DisplayIndex(pathTarget, pathProperty); index >= 0)
            return getAvm1DisplayProperty(pathTarget, index);
        return readSlot(pathTarget, avm1ExistingKey(pathTarget, pathProperty, caseSensitive));
    }
    for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it) {
        const auto key = avm1ExistingKey(*it, name, caseSensitive);
        if (*it && (*it)->hasAvm1Property(key))
            return (*it)->getAvm1Property(key);
    }
    for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it) {
        const auto key = avm1ExistingKey(*it, name, caseSensitive);
        const bool mismatchedThis = movie && movie->swf.version <= 5 &&
                                    key == "this" && name != "this";
        if (it->contains(key) && !mismatchedThis)
            return it->value(key);
    }
    const auto target = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
    if (const auto index = avm1DisplayIndex(target, name); index >= 0)
        return getAvm1DisplayProperty(target, index);
    if (!legacyPaths && name.compare(QStringLiteral("_root"),
                      caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive) == 0)
        return avm1RootScope ? AvmValue(avm1RootScope) : AvmValue(std::monostate{});
    if (!legacyPaths && name.compare(QStringLiteral("this"),
                      (caseSensitive || (movie && movie->swf.version <= 5 && !avm1LocalScopes.empty()))
                          ? Qt::CaseSensitive : Qt::CaseInsensitive) == 0)
        return avm1ExecutionTarget ? AvmValue(avm1ExecutionTarget)
                                   : (avm1Root ? AvmValue(avm1Root)
                                               : AvmValue(std::monostate{}));
    if (!legacyPaths && name.startsWith(QStringLiteral("_root."),
                        caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive) &&
        avm1RootScope) {
        const auto property = name.mid(6);
        auto value = AvmValue(avm1RootScope);
        for (const auto &part : property.split('.', Qt::SkipEmptyParts)) {
            const auto object = std::get_if<AvmObjectPtr>(&value);
            if (!object || !*object)
                return std::monostate{};
            if (const auto index = avm1DisplayIndex(*object, part); index >= 0)
                value = getAvm1DisplayProperty(*object, index);
            else
                value = (*object)->getAvm1Property(
                    avm1ExistingKey(*object, part, caseSensitive));
        }
        return value;
    }
    if (avm1ExecutionTarget) {
        const auto key = avm1ExistingKey(avm1ExecutionTarget, name, caseSensitive);
        if (avm1ExecutionTarget->hasAvm1Property(key))
            return readSlot(avm1ExecutionTarget, key);
        if (!legacyPaths) {
            const auto inherited = getAvm1Member(avm1ExecutionTarget, name);
            if (!std::holds_alternative<std::monostate>(inherited))
                return inherited;
        }
    }
    if (legacyPaths && name.compare(QStringLiteral("_root"), Qt::CaseInsensitive) == 0)
        return std::monostate{};
    return avm1Globals.value(avm1ExistingKey(avm1Globals, name, caseSensitive),
                             AvmValue(std::monostate{}));
}

void AvmSession::setAvm1ActionTarget(const AvmValue &target,
                                  const AvmObjectPtr &baseExecutionTarget) {
    const auto targetString = [this](const AvmValue &value) {
        return avm1vm::avm1String(value);
    };
    const auto path = std::holds_alternative<std::monostate>(target)
                          ? QString()
                          : targetString(target).trimmed();
    const auto pathForContext = path;
    if (std::holds_alternative<std::monostate>(target)) {
        if (movie && movie->swf.version <= 6) {
            avm1ExecutionTarget = baseExecutionTarget;
            avm1TargetPath = avm1ExecutionTarget
                                 ? avmString(avm1ExecutionTarget->get("__timelineTargetPath"))
                                 : QString();
        } else {
            avm1ExecutionTarget.reset();
            avm1TargetPath.clear();
        }
    } else {
        // SetTarget paths in one DoAction use its original timeline as their base.
        auto resolved = path.isEmpty()
                            ? baseExecutionTarget
                            : resolveAvm1TargetObject(AvmValue(path),
                                                      baseExecutionTarget);
        // Invalid SWF 5 tellTarget paths leave execution in the root timeline;
        // SWF 6+ keeps the unresolved target instead. A known `_levelN` that
        // is still loading is different from an invalid path: falling back to
        // the host root makes the following GotoFrame/Play actions retarget
        // the host while the GetURL load is pending (SWF5 menu-loop fixtures).
        bool pendingLevelTarget = false;
        auto globalPath = path;
        if (globalPath.startsWith(QLatin1Char('/')))
            globalPath.remove(0, 1);
        while (globalPath.endsWith(QLatin1Char('/')))
            globalPath.chop(1);
        static const QRegularExpression pendingLevelPath(
            QStringLiteral("^_level([0-9]+)(?:[/.:]|$)"),
            QRegularExpression::CaseInsensitiveOption);
        const auto pendingMatch = pendingLevelPath.match(globalPath);
        if (!resolved && movie && movie->swf.version == 5 &&
            pendingMatch.hasMatch()) {
            bool levelOk = false;
            const auto levelId = pendingMatch.captured(1).toInt(&levelOk);
            AvmSession *host = this;
            while (host->avm1ParentSession)
                host = host->avm1ParentSession;
            if (levelOk) {
                const auto level = host->avm1LoadedLevels.constFind(levelId);
                pendingLevelTarget = level != host->avm1LoadedLevels.cend() &&
                                     level->pending && !level->session;
            }
        }
        if (!resolved && movie && movie->swf.version == 5 &&
            !pendingLevelTarget)
            resolved = avm1Root;
        if (resolved && resolved != avm1Root &&
            avmString(resolved->get("name")).isEmpty()) {
            auto placementName = avmString(resolved->get("__timelineInstanceName"));
            if (placementName.isEmpty())
                placementName = avmString(resolved->get("__timelineInstanceHandle"));
            if (placementName.isEmpty()) {
                placementName = path;
                const auto separator = std::max(placementName.lastIndexOf(QLatin1Char('.')),
                                                placementName.lastIndexOf(QLatin1Char('/')));
                if (separator >= 0)
                    placementName = placementName.mid(separator + 1);
            }
            if (!placementName.isEmpty())
                resolved->set(QStringLiteral("name"), placementName);
        }
        avm1ExecutionTarget = resolved;
        static const QRegularExpression globalLevel(
            QStringLiteral("^_level[0-9]+(?:[/.:]|$)"),
            QRegularExpression::CaseInsensitiveOption);
        avm1TargetPath = globalLevel.match(globalPath).hasMatch()
                             ? globalPath
                             : resolved ? avmString(resolved->get("__timelineTargetPath"))
                                        : path;
        if (avm1TargetPath.isEmpty() && resolved == avm1Root)
            avm1TargetPath = QStringLiteral("_root");
    }
    avm1CurrentActionIsRoot = avm1ExecutionTarget && avm1ExecutionTarget == avm1Root;
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TARGET_CONTEXT")) {
        const auto describe = [](const AvmObjectPtr &object) {
            if (!object)
                return std::string("null");
            return avmString(object->get("__timelineTargetPath")).toStdString() +
                   "#" + std::to_string(uint16_t(std::clamp(
                       avmNumber(object->get("characterId")), 0., 65535.)));
        };
        Logger::global().scoped("avm1.target").debug(
            "SetTarget context path=" + pathForContext.toStdString() +
            " base=" + describe(baseExecutionTarget) +
            " selected=" + describe(avm1ExecutionTarget) +
            " targetType=" + std::to_string(target.index()));
    }
}

AvmValue AvmSession::getAvm1DisplayProperty(const AvmObjectPtr &object, int index) {
    static const QStringList properties = {
        QStringLiteral("_x"), QStringLiteral("_y"), QStringLiteral("_xscale"),
        QStringLiteral("_yscale"), QStringLiteral("_currentframe"),
        QStringLiteral("_totalframes"), QStringLiteral("_alpha"),
        QStringLiteral("_visible"), QStringLiteral("_width"),
        QStringLiteral("_height"), QStringLiteral("_rotation"),
        QStringLiteral("_target"), QStringLiteral("_framesloaded"),
        QStringLiteral("_name"), QStringLiteral("_droptarget"),
        QStringLiteral("_url"), QStringLiteral("_highquality"),
        QStringLiteral("_focusrect"), QStringLiteral("_soundbuftime"),
        QStringLiteral("_quality"), QStringLiteral("_xmouse"),
        QStringLiteral("_ymouse")};
    if (!object || index < 0 || index >= properties.size())
        return AvmValue(std::monostate{});
    if (index <= 3 || index == 10)
        return getAvm1DisplayTransformProperty(object, index);
    if (index == 4 || index == 5 || index == 8 || index == 9 ||
        index == 11 || index == 12)
        return getAvm1DisplayTimelineProperty(object, index);
    return getAvm1DisplayMetadataProperty(object, index);
}

namespace {

AvmValue avm1DisplayMember(const AvmObjectPtr &object, const QString &name,
                           const AvmValue &fallback) {
    return object->contains(name) ? object->get(name) : fallback;
}

} // namespace

AvmValue AvmSession::getAvm1DisplayTransformProperty(
    const AvmObjectPtr &object, int index) {
    // The script sees its own placement in parent space. The rendered
    // coordinates on a bound instance may include the entire ancestor chain.
    if ((index == 0 || index == 1) && object->contains("__matrixA")) {
        const auto key = index == 0 ? QStringLiteral("__matrixTx") : QStringLiteral("__matrixTy");
        return avmNumber(object->get(key)) / (65536. * 20.);
    }
    switch (index) {
    case 0: return avm1DisplayMember(object, QStringLiteral("x"), 0.);
    case 1: return avm1DisplayMember(object, QStringLiteral("y"), 0.);
    case 2:
        return std::abs(avmNumber(avm1DisplayMember(
                   object, QStringLiteral("scaleX"), 1.))) * 100.;
    case 3:
        return std::abs(avmNumber(avm1DisplayMember(
                   object, QStringLiteral("scaleY"), 1.))) * 100.;
    case 10:
        return avm1DisplayMember(object, QStringLiteral("rotation"), 0.);
    default: return AvmValue(std::monostate{});
    }
}

AvmValue AvmSession::getAvm1DisplayDimensionProperty(
    const AvmObjectPtr &object, int index) {
    QRectF bounds;
    if (movie && object->contains("__timelineOwner")) {
        const auto characterId = avmNumber(object->get("characterId"));
        const auto currentFrame = avmNumber(avm1DisplayMember(
            object, QStringLiteral("currentFrame"), 1.));
        if (std::isfinite(characterId) && characterId > 0. &&
            std::isfinite(currentFrame) && currentFrame >= 1.) {
            bounds = movie->characterBounds(
                uint16_t(std::clamp(characterId, 1., 65535.)),
                uint64_t(std::clamp(currentFrame - 1., 0.,
                                    double(UINT32_MAX))));
        }
    }
    if (!bounds.isEmpty()) {
        const auto scaleX = avmNumber(avm1DisplayMember(
            object, QStringLiteral("scaleX"), 1.));
        const auto scaleY = avmNumber(avm1DisplayMember(
            object, QStringLiteral("scaleY"), 1.));
        const auto rotation = avmNumber(avm1DisplayMember(
            object, QStringLiteral("rotation"), 0.));
        QTransform transform;
        transform.rotate(rotation);
        transform.scale(scaleX, scaleY);
        const auto displayedBounds = transform.mapRect(bounds);
        return index == 8 ? displayedBounds.width()
                          : displayedBounds.height();
    }
    const auto boundsKey = index == 8
        ? QStringLiteral("__timelineAvm1BoundsWidth")
        : QStringLiteral("__timelineAvm1BoundsHeight");
    if (object->contains(boundsKey))
        return object->get(boundsKey);
    return avm1DisplayMember(
        object, index == 8 ? QStringLiteral("width")
                           : QStringLiteral("height"),
        0.);
}

AvmValue AvmSession::getAvm1DisplayTimelineProperty(
    const AvmObjectPtr &object, int index) {
    const auto rootTarget = object == avm1Root;
    switch (index) {
    case 4:
        return rootTarget
                   ? avm1DisplayMember(object, QStringLiteral("currentFrame"),
                                       double(tick + 1))
                   : avm1DisplayMember(object, QStringLiteral("currentFrame"),
                                       1.);
    case 5:
        return rootTarget && movie
                   ? AvmValue(double(movie->timeline.frames.size()))
                   : avm1DisplayMember(object, QStringLiteral("totalFrames"),
                                       1.);
    case 8:
    case 9:
        return getAvm1DisplayDimensionProperty(object, index);
    case 11: {
        const auto path = avmString(object->get("__timelineTargetPath"));
        const auto firstDot = path.indexOf('.');
        if (firstDot < 0)
            return QStringLiteral("/");
        return path.mid(firstDot).replace('.', '/');
    }
    case 12:
        return rootTarget && movie
                   ? AvmValue(double(avm1RootFramesLoaded()))
                   : avm1DisplayMember(object, QStringLiteral("framesLoaded"),
                                       1.);
    default: return AvmValue(std::monostate{});
    }
}

AvmValue AvmSession::getAvm1DisplayMetadataProperty(
    const AvmObjectPtr &object, int index) {
    switch (index) {
    case 6:
        return avmNumber(avm1DisplayMember(
                   object, QStringLiteral("alpha"), 1.)) * 100.;
    case 7:
        return avm1DisplayMember(object, QStringLiteral("visible"), true);
    case 13:
        return avm1DisplayMember(object, QStringLiteral("name"), QString{});
    case 14:
        if (object->contains(QStringLiteral("__avm1DropTarget")))
            return object->get(QStringLiteral("__avm1DropTarget"));
        return movie && movie->swf.version < 6
                   ? AvmValue(std::monostate{})
                   : AvmValue(QString{});
    case 15: return movie ? AvmValue(movie->path) : AvmValue(QString{});
    case 16: return movie ? movie->stageQuality->highQuality() : 1.;
    case 17:
        {
            auto *stageSession = this;
            while (stageSession->avm1ParentSession)
                stageSession = stageSession->avm1ParentSession;
            return avm1DisplayMember(stageSession->avm1Root,
                                     QStringLiteral("focusRect"), 1.);
        }
    case 18:
        return avm1DisplayMember(object, QStringLiteral("soundBufferTime"),
                                 5.);
    case 19: return movie ? movie->stageQuality->name() : QStringLiteral("HIGH");
    case 20:
    case 21: {
        if (!hasPointerStagePosition)
            return 0.;
        // MovieClip._xmouse/_ymouse are stage-pointer coordinates expressed in
        // this clip's local space. The same transform helper also keeps AVM1
        // dragging in the dragged instance's parent coordinate space.
        const auto localPointer =
            avm1StagePointToLocal(object, pointerStagePosition);
        return index == 20 ? localPointer.x() : localPointer.y();
    }
    default: return AvmValue(std::monostate{});
    }
}

namespace {

/** Script positions are signed integer twips, truncated toward zero. */
void setAvm1Coordinate(const AvmObjectPtr &object, const QString &axis, const AvmValue &value) {
    const auto position = avmNumber(value);
    if (std::isnan(position) || std::holds_alternative<std::nullptr_t>(value))
        return;
    const double twips = std::isinf(position) ? double(INT32_MIN)
                         : std::clamp(position * 20., double(INT32_MIN), double(INT32_MAX));
    object->set(axis, std::trunc(twips) / 20.);
}

QString applyAvm1DisplayPropertyValue(
    const AvmObjectPtr &object, int index, const AvmValue &value) {
    QString transform;
    switch (index) {
    case 0:
        setAvm1Coordinate(object, QStringLiteral("x"), value);
        transform = QStringLiteral("x");
        break;
    case 1:
        setAvm1Coordinate(object, QStringLiteral("y"), value);
        transform = QStringLiteral("y");
        break;
    case 2:
        object->set(QStringLiteral("scaleX"),
                    avmNumber(value) / 100.);
        transform = QStringLiteral("scaleX");
        break;
    case 3:
        object->set(QStringLiteral("scaleY"),
                    avmNumber(value) / 100.);
        transform = QStringLiteral("scaleY");
        break;
    case 6:
        object->set(QStringLiteral("alpha"),
                    avmNumber(value) / 100.);
        break;
    case 7:
        // A display-property boolean is coerced with the
        // reference's AVM1 `set_visible`: the value becomes
        // a NUMBER, and Undefined/Null/NaN leave the flag
        // untouched, so SnakeMania's `body._visible = "0"`
        // hides the clip while `"false"` would not.
        if (const auto visible = avm1VisibleFlag(value))
            object->set(QStringLiteral("visible"), *visible);
        break;
    case 8:
        object->set(QStringLiteral("width"), avmNumber(value));
        break;
    case 9:
        object->set(QStringLiteral("height"), avmNumber(value));
        break;
    case 10:
        object->set(QStringLiteral("rotation"),
                    avmNumber(value));
        transform = QStringLiteral("rotation");
        break;
    case 13:
        object->set(QStringLiteral("name"), avmString(value));
        break;
    case 17:
        break;
    case 18:
        object->set(QStringLiteral("soundBufferTime"),
                    avmNumber(value));
        break;
    default:
        Logger::global().scoped("avm1.display").debug(
            "ignored read-only or unsupported SetProperty index " +
            std::to_string(index));
        break;
    }
    return transform;
}

} // namespace

/** @brief A missing explicit mode executes the operandless ToggleQuality action. */
void AvmSession::changeAvm1StageQuality(std::optional<StageQuality::Mode> requested) {
    if (!movie)
        return;
    auto &quality = *movie->stageQuality;
    const auto before = quality.mode;
    if (requested)
        quality.set(*requested);
    else
        quality.toggle();
    if (quality.mode != before) {
        for (auto *session = this; session; session = session->avm1ParentSession)
            ++session->renderRevision;
    }
}

/** @brief Coerce the numeric _highquality and named _quality stage properties. */
void AvmSession::setAvm1QualityProperty(int index, const AvmValue &value) {
    if (index == 19) {
        if (const auto requested = StageQuality::parse(avmString(value)))
            changeAvm1StageQuality(requested);
        return;
    }
    if (std::holds_alternative<std::monostate>(value) ||
        std::holds_alternative<std::nullptr_t>(value))
        return;
    const auto number = avmNumber(value);
    if (!std::isnan(number))
        changeAvm1StageQuality(number > 1.5 ? StageQuality::Best
                               : number == 0. ? StageQuality::Low : StageQuality::High);
}

void AvmSession::setAvm1DisplayProperty(
    const AvmValue &target, const AvmValue &indexValue,
    const AvmValue &value, const AvmObjectPtr &object,
    double propertyIndex) {
    if (!object || !std::isfinite(propertyIndex) ||
        propertyIndex < 0. || propertyIndex >= 22.) {
        Logger::global().scoped("avm1.display").debug(
            "ignored SetProperty target=" +
            avmString(target).toStdString() + " index=" +
            avmString(indexValue).toStdString() + " resolved=" +
            (object ? avmString(object->get("__timelineTargetPath"))
                          .toStdString()
                    : std::string("undefined")));
        return;
    }
    const auto index = int(std::trunc(propertyIndex));
    if (index == 16 || index == 19)
        return setAvm1QualityProperty(index, value);
    const auto previousName = index == 13 ? avmString(object->get("name")) : QString{};
    const auto transform = applyAvm1DisplayPropertyValue(
        object, index, value);
    auto *stageSession = this;
    while (stageSession->avm1ParentSession)
        stageSession = stageSession->avm1ParentSession;
    if (index == 17 && stageSession->avm1Root &&
        !std::holds_alternative<std::monostate>(value) &&
        !std::holds_alternative<std::nullptr_t>(value))
        stageSession->avm1Root->set(QStringLiteral("focusRect"), avm1FocusRectFlag(value));
    if (index == 13 && previousName != avmString(object->get("name")) &&
        (object->contains(QStringLiteral("__timelineOwner")) ||
         avmTruthy(object->get(QStringLiteral("__timelineDynamicClone"))))) {
        const auto newName = avmString(object->get("name"));
        const auto parentValue = object->get(QStringLiteral("parent"));
        const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
        if (parent && *parent) {
            const auto boundName = avmString(object->get("__timelineBoundName"));
            if (!boundName.isEmpty()) {
                const auto boundValue = (*parent)->get(boundName);
                const auto boundObject = std::get_if<AvmObjectPtr>(&boundValue);
                if (boundObject && *boundObject == object)
                    (*parent)->remove(boundName);
                object->remove("__timelineBoundName");
            }
            if (!newName.isEmpty())
                bindAvm1InstanceName(*parent, newName, object);
        }

        // Target paths and their descendants use the live MovieClip name. Keep the
        // diagnostic paths in sync so AVM1's _target and worker scalar keys observe
        // the same rename as SetTarget.
        std::function<void(const AvmObjectPtr &)> refreshTargetPaths;
        refreshTargetPaths = [this, &refreshTargetPaths](const AvmObjectPtr &clip) {
            if (!clip)
                return;
            const auto parentValue = clip->get("parent");
            const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            if (!parent || !*parent)
                return;
            const auto name = avmString(clip->get("name"));
            const auto parentPath = avmString((*parent)->get("__timelineTargetPath"));
            const auto targetPath = name.isEmpty()
                                        ? parentPath
                                        : parentPath + QLatin1Char('.') + name;
            clip->set("__timelineTargetPath", targetPath);
            const auto parentUnique = avmString((*parent)->get("__timelineUniquePath"));
            const auto depth = int(std::clamp(avmNumber(clip->get("depth")), 0., 65535.));
            const auto rootUnique = avm1Root
                                        ? avmString(avm1Root->get("__timelineUniquePath"))
                                        : QStringLiteral("_root");
            const auto uniqueBase = parentUnique.isEmpty()
                                        ? rootUnique
                                        : parentUnique;
            const auto segment = name.isEmpty()
                                     ? QStringLiteral("@%1").arg(depth)
                                     : name + QLatin1Char('#') + QString::number(depth);
            clip->set("__timelineUniquePath", uniqueBase + QLatin1Char('.') + segment);
            for (size_t childIndex = 0; childIndex < clip->childCount(); ++childIndex)
                refreshTargetPaths(clip->childAt(childIndex));
        };
        refreshTargetPaths(object);
    }
    // The reference's setters mutate the instance's one
    // authoritative matrix, so the placement cache the bounds
    // chain walks has to follow the write.
    if (!transform.isEmpty())
        syncDisplayMatrixCache(object, transform);
    if (qEnvironmentVariableIsSet(
            "NSR_TRACE_AVM1_DISPLAY")) {
        const auto path = avmString(
            object->get("__timelineTargetPath"));
        Logger::global().scoped("avm1.display").debug(
            "SetProperty target=" + path.toStdString() +
            " instance=" +
            avmString(object->get("__timelineInstanceKey"))
                .toStdString() +
            " index=" + std::to_string(index) +
            " value=" + avmString(value).toStdString() +
            " x=" + avmString(object->get("x")).toStdString() +
            " y=" + avmString(object->get("y")).toStdString() +
            " scaleX=" + avmString(object->get("scaleX")).toStdString() +
            " scaleY=" + avmString(object->get("scaleY")).toStdString());
    }
}

AvmValue AvmSession::getAvm1Member(const AvmObjectPtr &object, const QString &name) {
    if (!object)
        return std::monostate{};
    if (const auto index = avm1DisplayIndex(object, name); index >= 0)
        return getAvm1DisplayProperty(object, index);
    const auto version = movie ? movie->swf.version : uint8_t(6);
    auto current = object;
    for (unsigned depth = 0; current && depth < 32; ++depth) {
        const auto key = avm1ExistingKey(current, name, version >= 7);
        if (current->hasAvm1Property(key))
            return current->avm1PropertyVisible(key, version)
                       ? current->getAvm1Property(key) : AvmValue(std::monostate{});
        auto prototype = current->get("__proto__");
        if (!current->contains("__proto__") && current == object && version >= 5) {
            const auto className = current->contains("__avm1BuiltinClass")
                                       ? avmString(current->get("__avm1BuiltinClass"))
                                       : current->contains("__timelineTargetPath")
                                       ? QStringLiteral("MovieClip") : QStringLiteral("Object");
            const auto klass = avm1Globals.value(className);
            if (const auto callable = std::get_if<AvmCallablePtr>(&klass); callable && *callable)
                prototype = (*callable)->avm1Properties()->get("prototype");
        }
        const auto pointer = std::get_if<AvmObjectPtr>(&prototype);
        current = pointer ? *pointer : AvmObjectPtr{};
    }
    if (object == avm1Root) {
        const Avm1LoadedLevel *latestTargetClip = nullptr;
        for (auto it = avm1LoadedLevels.cbegin(); it != avm1LoadedLevels.cend(); ++it) {
            if (it->targetClip && it->session && it->session->avm1Root &&
                it->session->avm1Root->hasAvm1Property(name) &&
                (!latestTargetClip || it->executionSequence > latestTargetClip->executionSequence))
                latestTargetClip = &it.value();
        }
        if (latestTargetClip)
            return latestTargetClip->session->getAvm1Member(
                latestTargetClip->session->avm1Root, name);
    }
    return std::monostate{};
}

void AvmSession::setAvm1Member(const AvmObjectPtr &object, const QString &name,
                            const AvmValue &value) {
    if (!object)
        return;
    if (const auto index = avm1DisplayIndex(object, name); index >= 0)
        return setAvm1DisplayProperty(QString{}, double(index), value, object, index);
    const auto key = avm1ExistingKey(object, name, !movie || movie->swf.version >= 7);
    object->setAvm1Property(key, value);
    if (object == avm1Root && key.startsWith("__avm1Variable_"))
        avm1RootVariableNames.insert(key);
}

std::shared_ptr<const Avm1Program> AvmSession::resolveAvm1ActionProgram(
    const QByteArray &source, uint8_t version) {
    if (movie)
        return movie->avm1Program(source, version);
    auto program = std::make_shared<Avm1Program>();
    program->sourceBytes = source;
    program->swfVersion = version ? version : uint8_t(3);
    program->instructions = Movie::decodeActionRecords(source, program->swfVersion);
    return program;
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1HostFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    const std::function<AvmValue()> &pop,
    const std::function<bool(const ActionRecord &)> &branch) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (record.opcode) {
    case 0x01: // reserved/no-op action emitted by some button records
        return Avm1ActionGroupResult::Continue;
    case 0x08: // ToggleQuality
        if (!payload.isEmpty())
            return Avm1ActionGroupResult::Fail;
        changeAvm1StageQuality(std::nullopt);
        return Avm1ActionGroupResult::Continue;
    case 0x09: // stopSounds
        {
            activeTimelineStreams.clear();
            SoundEvent event;
            event.action = QStringLiteral("stopAll");
            timelineSoundEvents.push_back(std::move(event));
        }
        return Avm1ActionGroupResult::Continue;
    case 0x89: // strictMode: the bounded runtime does not apply its flag
        if (payload.size() != 1 ||
            (record.schemaDefined &&
             record.disposition != Avm1ActionDisposition::IgnoreAndContinue))
            return Avm1ActionGroupResult::Fail;
        Logger::global().scoped("avm1").debug(
            "ignored StrictMode flag " + std::to_string(uint8_t(payload[0])));
        return Avm1ActionGroupResult::Continue;
    case 0x83:
        return executeAvm1GetUrlFallback(record, payload);
    case 0x9d: // ActionIf fallback for hand-built records
        if (payload.size() != 2)
            return Avm1ActionGroupResult::Fail;
        if (avm1ConditionTruthy(pop(), record.swfVersion))
            return branch(record) ? Avm1ActionGroupResult::Branch
                                  : Avm1ActionGroupResult::Fail;
        return Avm1ActionGroupResult::Continue;
    case 0x99: // ActionJump fallback for hand-built records
        return branch(record) ? Avm1ActionGroupResult::Branch
                              : Avm1ActionGroupResult::Fail;
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1GetUrlFallback(
    const ActionRecord &record, const QByteArray &payload) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto urlEnd = payload.indexOf('\0');
    const auto targetEnd = urlEnd >= 0 ? payload.indexOf('\0', urlEnd + 1) : -1;
    if (urlEnd < 0 || targetEnd != payload.size() - 1)
        return Avm1ActionGroupResult::Fail;
    const auto url = decodeSwfText(payload.constData(), urlEnd, record.swfVersion);
    const auto target = decodeSwfText(payload.constData() + urlEnd + 1,
                                      targetEnd - urlEnd - 1, record.swfVersion);
    const auto fsCommandPrefix = QStringLiteral("FSCommand:");
    if (url.startsWith(fsCommandPrefix, Qt::CaseInsensitive)) {
        const auto command = url.mid(fsCommandPrefix.size());
        if (command.compare(QStringLiteral("fullscreen"), Qt::CaseInsensitive) == 0) {
            const auto argument = target.trimmed();
            if (argument.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
                argument == QStringLiteral("1"))
                pendingFullScreenRequest = true;
            else if (argument.compare(QStringLiteral("false"), Qt::CaseInsensitive) == 0 ||
                     argument == QStringLiteral("0"))
                pendingFullScreenRequest = false;
            else
                Logger::global().scoped("avm1.fscommand").debug(
                    "ignored invalid fullscreen argument " + argument.toStdString());
        } else {
            Logger::global().scoped("avm1.fscommand").debug(
                "ignored unsupported command " + command.toStdString());
        }
        return Avm1ActionGroupResult::Continue;
    }
    static const QRegularExpression levelPattern(
        QStringLiteral("^_level([0-9]+)$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = levelPattern.match(target);
    bool ok = false;
    const auto level = match.hasMatch() ? match.captured(1).toInt(&ok) : -1;
    if (ok && level > 0) {
        if (url.isEmpty())
            unloadAvm1Level(level);
        else
            loadAvm1Level(level, url);
        return Avm1ActionGroupResult::Continue;
    }
    Logger::global().scoped("avm1").debug(
        "ignored offline GetURL url=\"" + url.toStdString() +
        "\" target=\"" + target.toStdString() + "\"");
    return Avm1ActionGroupResult::Continue;
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1WaitForFrameFallbackGroup(
    uint8_t opcode, const QByteArray &payload, const QVector<ActionRecord> &records,
    qsizetype &index) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
    case 0x8a: { // waitForFrame: skip following records only if the frame is not loaded
        // Adobe defines a UI16 1-based frame index followed by the UI8 skip
        // count. Ruffle checks it against the CLIP's loaded frame count.
        if (payload.size() != 3)
            return Avm1ActionGroupResult::Fail;
        const auto frame = uint16_t(uint8_t(payload[0])) |
                           (uint16_t(uint8_t(payload[1])) << 8);
        const auto skip = uint16_t(uint8_t(payload[2]));
        // Diagnostic only: publish the reference's own decision for this wait, whose operand layout the
        // spec fixes as UI16 exprIndex then UI8 skip count (docs/swf-spec-19.txt:1832-1838, read by
        // ../RuffleTrace swf/src/avm1/read.rs:396-401) and whose test is frames_loaded >= min(exprIndex,
        // header_frames) with exprIndex 1-based (core/src/avm1/activation.rs:2381-2399).
        recordAvm1WaitForFrameObservation(frame, skip);
        if (!avm1WaitSatisfied) {
            // Frame not loaded yet: skip the action records this wait covers, then continue.
            for (uint16_t item = 0; item < skip; ++item) {
                if (index + 1 >= records.size())
                    break;
                ++index;
            }
        }
        return Avm1ActionGroupResult::Continue;
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

void AvmSession::recordAvm1WaitForFrameObservation(
    uint16_t expressionIndex, uint16_t skippedCount) {
    const auto headerFrames = movie ? uint16_t(movie->swf.frames) : uint16_t(0);
    const auto loadedFrames = avm1RootFramesLoaded();
    const auto referenceSatisfied = expressionIndex <= 16000 &&
        loadedFrames >= std::min<uint16_t>(expressionIndex, headerFrames);
    avm1WaitRan = true;
    avm1WaitSatisfied = referenceSatisfied;
    avm1WaitFrameArg = expressionIndex;
    avm1WaitFramesLoaded = loadedFrames;
    avm1WaitHeaderFrames = headerFrames;
    avm1WaitSkipped = referenceSatisfied ? 0 : skippedCount;
}

bool AvmSession::executeAvm1DisplayPropertyRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<AvmValue(const AvmObjectPtr &, int)> &getProperty) {
    if (instruction.source != VmSource::Avm1)
        return false;
    return executeVmDisplayPropertyOperation(
        instruction, stack, pop,
        [&](AvmValue target, AvmValue indexValue) {
            const auto propertyIndex = avm1vm::legacyNumber(indexValue, instruction.sourceVersion);
            const auto object = resolveTarget(
                target, avm1ExecutionTarget);
            if (!std::isfinite(propertyIndex) ||
                propertyIndex <= -1. || propertyIndex >= 22.)
                return AvmValue(std::monostate{});
            const auto index = int(std::trunc(propertyIndex));
            const auto value = getProperty(object, index);
            const auto targetName = avmString(target);
            if (qEnvironmentVariableIsSet(
                    "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                avm1CurrentActionIsRoot) {
                Logger::global().scoped("avm1.level.property").debug(
                    "offset=" + std::to_string(currentOffset) +
                    " target=" + targetName.toStdString() +
                    " index=" + std::to_string(index) +
                    " resolved=" +
                    (object ? avmString(object->get("__timelineTargetPath"))
                                  .toStdString()
                            : std::string("undefined")) +
                    " value=" + avmString(value).toStdString());
            }
            return value;
        },
        [&](AvmValue target, AvmValue indexValue, AvmValue value) {
            const auto propertyIndex = std::trunc(
                avm1vm::legacyNumber(indexValue, instruction.sourceVersion));
            const auto object = resolveTarget(
                target, avm1ExecutionTarget);
            setAvm1DisplayProperty(target, indexValue, value, object,
                                   propertyIndex);
        });

}

bool AvmSession::executeAvm1VariableRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmValue(const QString &)> &readVariable,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable,
    const std::function<bool(const QString &)> &traceCollisionVariable,
    const std::function<bool(const QString &)> &traceLevelVariable,
    const std::function<bool(const QString &)> &traceVarMatch) {
    const auto traceVariableAccess = [&](const QString &name,
                                         const AvmValue &value,
                                         const char *operation) {
        const auto targetPath = [&] {
            return avm1ExecutionTarget
                       ? avmString(avm1ExecutionTarget->get(
                                       "__timelineTargetPath"))
                             .toStdString()
                       : std::string("undefined");
        };
        if (traceCollisionVariable(name))
            Logger::global().scoped("avm1.collision.variable").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString() + " in=" + targetPath());
        if (traceLevelVariable(name))
            Logger::global().scoped("avm1.level.variable").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString());
        if (traceVarMatch(name))
            Logger::global().scoped("avm1.var").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString() + " in=" + targetPath());
    };
    return avm1vm::executeVariableOperation(
        instruction, stack, pop,
        [&](const QString &name) {
            const auto value = readVariable(name);
            traceVariableAccess(name, value, "read");
            return value;
        },
        [&](const QString &name, const AvmValue &value) {
            traceVariableAccess(name, value, "write");
            storeVariable(name, value);
        });
}

bool AvmSession::executeAvm1VariableDefinitionRuntimeGroup(
    const VmInstruction &instruction, const std::function<AvmValue()> &pop,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    const bool caseSensitive = !movie || movie->swf.version >= 7;
    return executeVmLocalDefinition(
        instruction, pop,
        [&](AvmValue nameValue, AvmValue value) {
            const auto name = avmString(nameValue);
            if (!avm1LocalScopes.empty())
                avm1LocalScopes.back().insert(
                    avm1ExistingKey(avm1LocalScopes.back(), name, caseSensitive),
                    std::move(value));
            else
                storeVariable(name, value);
        },
        [&](AvmValue nameValue) {
            const auto name = avmString(nameValue);
            if (!avm1LocalScopes.empty()) {
                const auto key = avm1ExistingKey(avm1LocalScopes.back(), name,
                                                 caseSensitive);
                if (!avm1LocalScopes.back().contains(key))
                    avm1LocalScopes.back().insert(key, std::monostate{});
            } else {
                const auto globalKey = avm1ExistingKey(avm1Globals, name,
                                                       caseSensitive);
                const auto rootKey = avm1Root
                                         ? avm1ExistingKey(avm1Root, name,
                                                           caseSensitive)
                                         : name;
                const auto exists = avm1Globals.contains(globalKey) ||
                                    (avm1Root && avm1Root->contains(rootKey));
                if (!exists)
                    storeVariable(name, std::monostate{});
            }
        });
}

bool AvmSession::executeAvm1EnumerationRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable) {
    return executeVmEnumeration(
        instruction, pop,
        [&](AvmValue nameValue) { return readVariable(avmString(nameValue)); },
        [&](AvmValue value) { pushAvm1Enumeration(stack, value, instruction.sourceVersion); });
}

void AvmSession::pushAvm1Enumeration(std::vector<AvmValue> &stack,
                                  const AvmValue &value, uint8_t sourceVersion) const {
    // Ruffle's AVM1 reader uses undefined as the for-in end sentinel;
    // Adobe's SWF v10 text instead describes a null sentinel.
    Q_UNUSED(sourceVersion);
    stack.emplace_back(std::monostate{});
    const auto object = std::get_if<AvmObjectPtr>(&value);
    if (!object || !*object)
        return;
    auto names = (*object)->propertyNames();
    names.erase(std::remove_if(names.begin(), names.end(), [&](const QString &name) {
        return (name.startsWith(QStringLiteral("__avm1Builtin"))) ||
               !(*object)->avm1PropertyEnumerable(name) ||
               !(*object)->avm1PropertyVisible(name, movie ? movie->swf.version : 6);
    }), names.end());
    if (avmTruthy((*object)->get("__avm1Array"))) {
        // Array indices are enumerated from the largest to the smallest.
        const auto length = avmNumber((*object)->get("length"));
        const auto count = std::isfinite(length) ? int(std::clamp(length, 0., 4096.)) : 0;
        for (int i = 0; i < count; ++i) {
            const auto key = QString::number(i);
            if ((*object)->contains(key))
                stack.emplace_back(key);
        }
        return;
    }
    const bool timelineObject = (*object)->contains("__timelineTargetPath");
    const auto builtinClass = (*object)->contains("__avm1BuiltinClass")
        ? avmString((*object)->get("__avm1BuiltinClass"))
        : avmString((*object)->get("__avm1BuiltinPrototype"));
    if (builtinClass == "TextSnapshot") {
        names = { "getTextRunInfo", "setSelectColor", "findText", "hitTestTextNearPos",
                  "getSelectedText", "getText", "getSelected", "setSelected", "getCount" };
    } else if (builtinClass == "Sound") {
        names.clear();
    }
    if (timelineObject) {
        // Keep internal timeline bookkeeping and MovieClip built-ins out of enumeration.
        static const QSet<QString> builtInProperties = {
            QStringLiteral("characterid"), QStringLiteral("currentframe"),
            QStringLiteral("totalframes"), QStringLiteral("playing"),
            QStringLiteral("framesloaded"), QStringLiteral("name"),
            QStringLiteral("x"), QStringLiteral("y"),
            QStringLiteral("scalex"), QStringLiteral("scaley"),
            QStringLiteral("alpha"), QStringLiteral("visible"),
            QStringLiteral("width"), QStringLiteral("height"),
            QStringLiteral("rotation"), QStringLiteral("target"),
            QStringLiteral("droptarget"), QStringLiteral("url"),
            QStringLiteral("highquality"), QStringLiteral("focusrect"),
            QStringLiteral("soundbuffertime"), QStringLiteral("quality"),
            QStringLiteral("mousex"), QStringLiteral("mousey")};
        names.erase(std::remove_if(names.begin(), names.end(),
                                   [&](const QString &name) {
                                       return (name.startsWith(QStringLiteral("__")) &&
                                               !name.startsWith(QStringLiteral("__avm1Variable_"))) ||
                                              builtInProperties.contains(name.toLower());
                                   }),
                    names.end());
    }
    if (timelineObject)
        for (auto &name : names)
            name = avm1VariableName(name);
    if (builtinClass == "TextSnapshot") {
        for (auto it = names.crbegin(); it != names.crend(); ++it)
            stack.emplace_back(*it);
        return;
    }
    names.sort(Qt::CaseSensitive);
    for (auto it = names.crbegin(); it != names.crend(); ++it)
        stack.emplace_back(*it);
}

bool AvmSession::executeAvm1MemberRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmValue(const AvmObjectPtr &, const QString &)> &getMember,
    const std::function<void(const AvmObjectPtr &, const QString &, const AvmValue &)> &setMember) {
    return avm1vm::executeMemberOperation(
        instruction, stack, pop,
        [&](AvmValue target, const QString &name) {
            if (const auto string = std::get_if<QString>(&target);
                string && name.compare(QStringLiteral("length"), Qt::CaseInsensitive) == 0)
                return AvmValue(double(string->size()));
            if (const auto fn = std::get_if<AvmCallablePtr>(&target); fn && *fn)
                return getMember((*fn)->avm1Properties(), name);
            if (const auto object = std::get_if<AvmObjectPtr>(&target);
                object && *object) {
                const auto value = getMember(*object, name);
                if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                    avm1CurrentActionIsRoot && currentOffset < 600)
                    Logger::global().scoped("avm1.level.member").debug(
                        "offset=" + std::to_string(currentOffset) + " object=" +
                        avmString((*object)->get("__timelineTargetPath")).toStdString() +
                        " name=" + name.toStdString() + " value=" +
                        avmString(value).toStdString());
                return value;
            }
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                avm1CurrentActionIsRoot && currentOffset < 600)
                Logger::global().scoped("avm1.level.member").debug(
                    "offset=" + std::to_string(currentOffset) +
                    " object=undefined name=" + name.toStdString() +
                    " value=undefined");
            return AvmValue(std::monostate{});
        },
        [&](AvmValue target, const QString &name, AvmValue value) {
            if (const auto fn = std::get_if<AvmCallablePtr>(&target); fn && *fn)
                setMember((*fn)->avm1Properties(), name, value);
            else if (const auto object = std::get_if<AvmObjectPtr>(&target); object && *object)
                setMember(*object, name, value);
        });
}

bool AvmSession::executeAvm1OfflineRequestRuntimeGroup(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop) {
    if (instruction.source != VmSource::Avm1 || payload.size() != 1)
        return false;
    return executeVmOfflineRequest(
        instruction, pop,
        [&](const VmInstruction &, AvmValue url, AvmValue target) {
            const auto flags = uint8_t(payload[0]);
            const auto urlText = avmString(url);
            const auto targetText = avmString(target);
            const auto fsCommandPrefix = QStringLiteral("FSCommand:");
            if (urlText.startsWith(fsCommandPrefix, Qt::CaseInsensitive)) {
                const auto command = urlText.mid(fsCommandPrefix.size());
                if (command.compare(QStringLiteral("fullscreen"), Qt::CaseInsensitive) == 0) {
                    const auto argument = targetText.trimmed();
                    if (argument.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0 ||
                        argument == QStringLiteral("1"))
                        pendingFullScreenRequest = true;
                    else if (argument.compare(QStringLiteral("false"), Qt::CaseInsensitive) == 0 ||
                             argument == QStringLiteral("0"))
                        pendingFullScreenRequest = false;
                    else
                        Logger::global().scoped("avm1.fscommand").debug(
                            "ignored invalid fullscreen argument " + argument.toStdString());
                } else {
                    Logger::global().scoped("avm1.fscommand").debug(
                        "ignored unsupported command " + command.toStdString());
                }
                return;
            }
            if (flags & 0x80u) {
                loadAvm1Variables(urlText, target);
                return;
            }
            static const QRegularExpression levelPattern(
                QStringLiteral("^_level([0-9]+)$"),
                QRegularExpression::CaseInsensitiveOption);
            const auto levelMatch = levelPattern.match(targetText);
            bool levelOk = false;
            const auto levelId = levelMatch.hasMatch()
                                     ? levelMatch.captured(1).toInt(&levelOk)
                                     : -1;
            if (levelOk && levelId > 0) {
                if (urlText.isEmpty())
                    unloadAvm1Level(levelId);
                else
                    loadAvm1Level(levelId, urlText);
                return;
            }
            if (flags & 0x40u) {
                const auto contextTarget = avm1ExecutionTarget ? avm1ExecutionTarget
                                                               : avm1Root;
                auto targetObject = resolveAvm1TargetObject(target, contextTarget);
                if (targetObject == avm1Root && avm1Root) {
                    if (urlText.isEmpty())
                        unloadAvm1Level(1);
                    else
                        loadAvm1Level(1, urlText);
                    return;
                }
                if (targetObject && targetObject->contains(
                                        QStringLiteral("__timelineTargetPath"))) {
                    if (urlText.isEmpty())
                        unloadAvm1TargetClip(targetObject);
                    else
                        loadAvm1TargetClip(urlText, targetObject);
                    return;
                }
            }
            Logger::global().scoped("avm1").debug(
                QStringLiteral("ignored offline GetURL2 action url=\"%1\" target=\"%2\" flags=0x%3")
                    .arg(urlText, targetText)
                    .arg(flags, 2, 16, QLatin1Char('0'))
                    .toStdString());
        });
}

bool AvmSession::executeAvm1WaitForFrameRuntimeGroup(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop) {
    if (instruction.source != VmSource::Avm1 ||
        payload.size() !=
            (instruction.opcode == VmOpcode::WaitForFrame ? 3 : 1))
        return false;
    return executeVmWaitForFrame(
        instruction, pop,
        [&](const VmInstruction &waitInstruction) {
            if (waitInstruction.opcode == VmOpcode::WaitForFrame) {
                const auto frame = uint16_t(uint8_t(payload[0])) |
                                   (uint16_t(uint8_t(payload[1])) << 8);
                // Adobe's Frame is 1-based. The shared observation helper
                // applies the loaded-frame predicate and records its skip
                // count for the action-record dispatcher.
                recordAvm1WaitForFrameObservation(
                    frame, uint16_t(uint8_t(payload[2])));
                // The action-record loop owns the cursor and consumes the
                // following-record skip count when the requested frame is not
                // loaded.
                avm1PendingWaitSkips = avm1WaitSatisfied
                                       ? uint16_t(0)
                                       : avm1WaitSkipped;
                Logger::global().scoped("avm1").debug(
                    "waitForFrame frame=" + std::to_string(frame) +
                    " satisfied=" + std::to_string(avm1WaitSatisfied ? 1 : 0) +
                    " skipped=" + std::to_string(avm1WaitSkipped));
            } else {
                Logger::global().scoped("avm1").debug(
                    "satisfied offline WaitForFrame2 action");
            }
        });
}

} // namespace nsr
