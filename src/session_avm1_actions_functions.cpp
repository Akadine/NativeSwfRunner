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

avm1_action_helpers::Avm1ActionGroupResult
AvmSession::executeAvm1NonBuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack,
    const std::function<bool(const AvmValue &,
                             const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto rootReceiver = std::get_if<AvmObjectPtr>(&receiver);
    if (rootReceiver && *rootReceiver && *rootReceiver == avm1Root &&
        method.compare(QStringLiteral("loadMovie"), Qt::CaseInsensitive) == 0) {
        if (!arguments.empty() && loadAvm1Level(1, avmString(arguments.front()))) {
            // A root replacement is requested by the host frame's action
            // block; the loaded movie first participates in the following
            // player pass, not the pass that issued the load.
            if (auto level = avm1LoadedLevels.find(1); level != avm1LoadedLevels.end())
                level->advanceSkip = 1;
        }
        stack.push_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
    }
    if (rootReceiver && *rootReceiver) {
        const auto member = getAvm1Member(*rootReceiver, method);
        if (const auto function = std::get_if<AvmCallablePtr>(&member); function && *function) {
            avm1FunctionCallSucceeded = true;
            stack.push_back((*function)->call(*rootReceiver, arguments));
            return avm1FunctionCallSucceeded ? Avm1ActionGroupResult::Continue
                                             : Avm1ActionGroupResult::Fail;
        }
    }
    const bool asksBytes =
        method.compare(QStringLiteral("getBytesTotal"), Qt::CaseInsensitive) == 0 ||
        method.compare(QStringLiteral("getBytesLoaded"), Qt::CaseInsensitive) == 0;
    if (rootReceiver && *rootReceiver && asksBytes) {
        const auto isTotal =
            method.compare(QStringLiteral("getBytesTotal"), Qt::CaseInsensitive) == 0;
        const auto size = *rootReceiver == avm1Root
                              ? (movie ? double(QFileInfo(movie->path).size()) : 0.)
                              : avmNumber((*rootReceiver)->get(
                                    isTotal ? QStringLiteral("bytesTotal")
                                            : QStringLiteral("bytesLoaded")));
        stack.push_back(std::max(1., size));
    } else if (rootReceiver && *rootReceiver && *rootReceiver == avm1Root) {
        if (method.compare(QStringLiteral("gotoAndStop"), Qt::CaseInsensitive) == 0 ||
            method.compare(QStringLiteral("gotoAndPlay"), Qt::CaseInsensitive) == 0) {
            const auto frame = arguments.empty() ? AvmValue(std::monostate{})
                                                 : arguments.front();
            rootNavigation(frame, arguments,
                           method.compare(QStringLiteral("gotoAndPlay"),
                                          Qt::CaseInsensitive) == 0);
            stack.push_back(std::monostate{});
        } else {
            Logger::global().scoped("avm1").debug(
                "unsupported root CallMethod " + method.toStdString());
            return Avm1ActionGroupResult::Fail;
        }
    } else if ((method.compare(QStringLiteral("gotoAndStop"), Qt::CaseInsensitive) == 0 ||
                method.compare(QStringLiteral("gotoAndPlay"), Qt::CaseInsensitive) == 0) &&
               rootReceiver && *rootReceiver && !arguments.empty()) {
        const auto play = method.compare(QStringLiteral("gotoAndPlay"),
                                         Qt::CaseInsensitive) == 0;
        childNavigation(*rootReceiver, arguments.front(), play);
        stack.push_back(std::monostate{});
    } else {
        Logger::global().scoped("avm1").debug(
            "unsupported CallMethod " + method.toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Continue;
}

namespace {

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
executeAvm1StringBuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments, std::vector<AvmValue> &stack,
    uint8_t version) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto source = std::get_if<QString>(&receiver);
    if (!source)
        return std::nullopt;
    const auto name = version >= 7 ? method : method.toLower();
    const auto arg = [&](size_t index) -> AvmValue {
        return index < arguments.size() ? arguments[index] : AvmValue(std::monostate{});
    };
    const auto missing = [&](size_t index) {
        return std::holds_alternative<std::monostate>(arg(index));
    };
    const auto index = [&](size_t i) {
        return qsizetype(avm1vm::toInt32(arg(i), version));
    };
    const auto length = source->size();
    const auto bounded = [length](qsizetype value, bool fromEnd) {
        if (fromEnd && value < 0)
            value += length;
        return std::clamp(value, qsizetype(0), length);
    };
    AvmValue result;
    if (name == "charAt" || name == "charat") {
        const auto position = index(0);
        result = position >= 0 && position < length ? source->mid(position, 1) : QString{};
    } else if (name == "charCodeAt" || name == "charcodeat") {
        const auto position = index(0);
        result = position >= 0 && position < length ? double(source->at(position).unicode())
                 : version == 5 && position >= 0 ? 0. : std::numeric_limits<double>::quiet_NaN();
    } else if (name == "concat") {
        auto joined = *source;
        for (const auto &value : arguments)
            joined += avm1vm::legacyString(value, version);
        result = joined;
    } else if (name == "indexOf" || name == "indexof" ||
               name == "lastIndexOf" || name == "lastindexof") {
        if (!arguments.empty()) {
            const auto pattern = avm1vm::legacyString(arg(0), version);
            const bool last = name.startsWith("last");
            const auto start = missing(1) ? (last ? length : 0) : index(1);
            if (last) {
                if (start < 0)
                    result = -1.;
                else {
                    const auto end = std::min(length, start + pattern.size());
                    result = double(source->left(end).lastIndexOf(pattern));
                }
            } else {
                result = double(start > length ? -1 : source->indexOf(pattern, std::max(qsizetype(0), start)));
            }
        }
    } else if (name == "slice" || name == "substr" || name == "substring") {
        if (!arguments.empty()) {
            const bool fromEnd = name != "substring";
            auto start = bounded(index(0), fromEnd);
            auto end = missing(1) ? length : bounded(index(1), fromEnd);
            if (name == "substr") {
                const auto count = missing(1) ? length : index(1);
                end = bounded(start + count, true);
            } else if (name == "substring" && end < start) {
                std::swap(start, end);
            }
            result = source->mid(start, std::max(qsizetype(0), end - start));
        }
    } else if (name == "split") {
        const auto limit = missing(1) ? qsizetype(4096) : std::clamp(index(1), qsizetype(0), qsizetype(4096));
        const auto delimiter = missing(0) && version == 5 ? QStringLiteral(",") : avm1vm::legacyString(arg(0), version);
        QStringList pieces;
        if ((missing(0) && version != 5) || (delimiter.isEmpty() && version == 5))
            pieces = {*source};
        else if (delimiter.isEmpty()) {
            for (qsizetype i = 0; i < std::min(length, limit); ++i)
                pieces << source->mid(i, 1);
        } else {
            qsizetype from = 0;
            while (pieces.size() < limit) {
                const auto next = source->indexOf(delimiter, from);
                if (next < 0) {
                    pieces << source->mid(from);
                    break;
                }
                pieces << source->mid(from, next - from);
                from = next + delimiter.size();
            }
        }
        if (pieces.size() > limit)
            pieces = pieces.mid(0, limit);
        auto array = std::make_shared<AvmObject>();
        array->set("__avm1Array", true);
        array->set("length", double(pieces.size()));
        for (qsizetype i = 0; i < pieces.size(); ++i)
            array->set(QString::number(i), pieces[i]);
        result = array;
    } else if (name == "toLowerCase" || name == "tolowercase") {
        result = source->toLower();
    } else if (name == "toUpperCase" || name == "touppercase") {
        result = source->toUpper();
    } else {
        return std::nullopt;
    }
    stack.push_back(std::move(result));
    return Avm1ActionGroupResult::Continue;
}

} // namespace

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
AvmSession::executeAvm1BuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto version = movie ? movie->swf.version : uint8_t(6);
    if (method.compare(QStringLiteral("hasOwnProperty"),
                       version < 7 ? Qt::CaseInsensitive : Qt::CaseSensitive) == 0) {
        const auto object = std::get_if<AvmObjectPtr>(&receiver);
        const auto name = arguments.empty() ? QString{} : avmString(arguments.front());
        if (object && *object && (*object)->hasAvm1Property(name))
            stack.emplace_back(true);
        else
            stack.emplace_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
    }
    if (const auto callable = std::get_if<AvmCallablePtr>(&receiver);
        callable && method.compare("fromCharCode", version < 7 ? Qt::CaseInsensitive : Qt::CaseSensitive) == 0) {
        const auto stringClass = avm1Globals.value("String");
        if (const auto klass = std::get_if<AvmCallablePtr>(&stringClass); klass && *klass == *callable) {
            QString result;
            for (const auto &arg : arguments) {
                const auto code = uint16_t(avm1vm::toInt32(arg, version));
                if (!code)
                    break;
                result.append(QChar(code));
            }
            stack.push_back(result);
            return Avm1ActionGroupResult::Continue;
        }
    }
    if (const auto result = executeAvm1StringBuiltinMethodCall(
            method, receiver, arguments, stack, version))
        return result;
    if (const auto result = executeAvm1KeyIsDownMethodCall(
            method, receiver, arguments, stack))
        return result;
    if (const auto result = executeAvm1MathMethodCall(
            method, receiver, arguments, stack))
        return result;
    if (method.compare(QStringLiteral("hitTest"), Qt::CaseInsensitive) == 0)
        return avm1_action_helpers::executeAvm1HitTestMethod(
            receiver, arguments, stack);
    if (std::holds_alternative<std::monostate>(receiver) ||
        std::holds_alternative<std::nullptr_t>(receiver)) {
        // AVM1 CallMethod on null or undefined yields undefined and
        // continues; it does not reject the containing action block.
        stack.emplace_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
    }
    return std::nullopt;
}

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
AvmSession::executeAvm1KeyIsDownMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (method.compare(QStringLiteral("isDown"), Qt::CaseInsensitive) != 0)
        return std::nullopt;
    const auto keyObject = std::get_if<AvmObjectPtr>(&receiver);
    if (keyObject && *keyObject && *keyObject == avm1KeyObject) {
        if (arguments.empty()) {
            stack.emplace_back(false);
        } else {
            const auto code = avmNumber(arguments.front());
            stack.push_back(std::isfinite(code) &&
                            avm1Input.isDown(int(std::trunc(code))));
        }
    } else if (std::holds_alternative<std::monostate>(receiver) ||
               std::holds_alternative<std::nullptr_t>(receiver)) {
        stack.emplace_back(std::monostate{});
    } else {
        Logger::global().scoped("avm1").debug(
            "unsupported isDown receiver " + avmString(receiver).toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Continue;
}

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
AvmSession::executeAvm1MathMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto mathObject = std::get_if<AvmObjectPtr>(&receiver);
    if (!mathObject || !*mathObject || *mathObject != avm1MathObject)
        return std::nullopt;
    const auto result = avm1MathCall(method, arguments);
    if (!result) {
        Logger::global().scoped("avm1").debug(
            "unsupported Math method " + method.toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    stack.push_back(*result);
    return Avm1ActionGroupResult::Continue;
}


avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1FunctionCallFallbackGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, bool traceAvm1,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (opcode == 0x3d)
        return executeAvm1CallFunctionFallback(stack, pop, traceAvm1,
                                               readVariable);
    if (opcode == 0x40)
        return executeAvm1NewObjectFallback(stack, pop, readVariable);
    return Avm1ActionGroupResult::Unhandled;
}

namespace {

avm1_action_helpers::Avm1ActionGroupResult executeAvm1BuiltinFunctionCall(
    const QString &functionName, const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (functionName.compare(QStringLiteral("eval"), Qt::CaseInsensitive) == 0) {
        if (arguments.empty()) {
            stack.emplace_back(std::monostate{});
            return Avm1ActionGroupResult::Continue;
        }
        const auto expression = avmString(arguments.front()).trimmed();
        bool numeric = false;
        const auto number = expression.toDouble(&numeric);
        if (numeric) {
            stack.push_back(number);
            return Avm1ActionGroupResult::Continue;
        }
        bool simplePath = !expression.isEmpty();
        for (const auto character : expression)
            simplePath = simplePath &&
                         (character.isLetterOrNumber() || character == '_' ||
                          character == '$' || character == '.' || character == '/');
        if (!simplePath) {
            Logger::global().scoped("avm1").debug(
                "unsupported eval expression " + expression.toStdString());
            stack.emplace_back(std::monostate{});
            return Avm1ActionGroupResult::Continue;
        }
        stack.push_back(readVariable(expression));
        return Avm1ActionGroupResult::Continue;
    }
    if (functionName.compare(QStringLiteral("int"), Qt::CaseInsensitive) == 0) {
        const auto value = arguments.empty() ? 0. : avmNumber(arguments.front());
        stack.push_back(std::isfinite(value) ? std::trunc(value) : 0.);
        return Avm1ActionGroupResult::Continue;
    }
    return Avm1ActionGroupResult::Unhandled;
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1CallFunctionFallback(
    std::vector<AvmValue> &stack, const std::function<AvmValue()> &pop,
    bool traceAvm1,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (stack.size() < 2)
        throw std::runtime_error("AVM1 CallFunction needs a name and argument count");
    const auto functionName = avmString(pop());
    const auto argumentCount = int(std::clamp(avmNumber(pop()), 0., 256.));
    if (size_t(argumentCount) > stack.size())
        throw std::runtime_error("AVM1 CallFunction argument count exceeds stack depth");
    auto arguments = popVmArgumentsInPopOrder(uint32_t(argumentCount), pop);
    const auto builtinResult = executeAvm1BuiltinFunctionCall(
        functionName, arguments, stack, readVariable);
    if (builtinResult != Avm1ActionGroupResult::Unhandled)
        return builtinResult;
    auto targetFunction = readVariable(functionName);
    auto receiver = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
    if (movie && movie->swf.version >= 5) {
        const auto separator = std::max(functionName.lastIndexOf('.'), functionName.lastIndexOf(':'));
        if (separator > 0) {
            const auto prefix = functionName.left(separator);
            auto object = resolveAvm1TargetObject(prefix, receiver);
            if (!object) {
                const auto candidate = readVariable(prefix);
                if (const auto pointer = std::get_if<AvmObjectPtr>(&candidate))
                    object = *pointer;
            }
            if (object) {
                receiver = object;
                targetFunction = getAvm1Member(object, functionName.mid(separator + 1));
            }
        }
    }
    if (const auto callable = std::get_if<AvmCallablePtr>(&targetFunction);
        callable && *callable) {
        avm1FunctionCallSucceeded = true;
        if (traceAvm1)
            Logger::global().scoped("avm1.function").debug(
                "call " + functionName.toStdString() + " arguments=" +
                std::to_string(arguments.size()));
        stack.push_back((*callable)->call(receiver, arguments));
        return avm1FunctionCallSucceeded ? Avm1ActionGroupResult::Continue
                                         : Avm1ActionGroupResult::Fail;
    }
    Logger::global().scoped("avm1").debug(
        "unsupported CallFunction " + functionName.toStdString());
    return Avm1ActionGroupResult::Fail;
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1NewObjectFallback(
    std::vector<AvmValue> &stack, const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto functionName = avmString(pop());
    const auto rawArgumentCount = avmNumber(pop());
    if (!std::isfinite(rawArgumentCount) || rawArgumentCount < 0. ||
        rawArgumentCount > 256.)
        throw std::runtime_error("AVM1 NewObject argument count is outside the limit");
    const auto argumentCount = size_t(std::trunc(rawArgumentCount));
    if (argumentCount > stack.size())
        throw std::runtime_error("AVM1 NewObject argument count exceeds stack depth");
    auto arguments = popVmArgumentsInPopOrder(uint32_t(argumentCount), pop);
    const auto constructorValue = readVariable(functionName);
    const auto constructor = std::get_if<AvmCallablePtr>(&constructorValue);
    if (!constructor || !*constructor || !(*constructor)->constructible()) {
        Logger::global().scoped("avm1").debug(
            "unsupported NewObject constructor " + functionName.toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    const auto instance = std::make_shared<AvmObject>();
    avm1FunctionCallSucceeded = true;
    stack.push_back((*constructor)->construct(arguments, instance));
    return avm1FunctionCallSucceeded ? Avm1ActionGroupResult::Continue
                                     : Avm1ActionGroupResult::Fail;
}

AvmValue AvmSession::executeAvm1FunctionBody(
    const std::shared_ptr<const Avm1Program> &program,
    const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &target, std::vector<AvmValue> *registers,
    const AvmObjectPtr &constructedThis,
    const std::function<void()> &bindParameters) {
    avm1LocalScopes.emplace_back();
    if (constructedThis)
        avm1LocalScopes.back().insert(QStringLiteral("this"), constructedThis);
    bindParameters();
    avm1FunctionReturns.emplace_back();
    bool succeeded = false;
    try {
        auto context = target;
        if (constructedThis) {
            const auto callTarget = constructedThis->get("__avm1CallFunctionTarget");
            if (const auto owner = std::get_if<AvmObjectPtr>(&callTarget);
                owner && *owner) {
                context = *owner;
            } else if (constructedThis->contains("__timelineTargetPath")) {
                context = constructedThis;
            }
        }
        succeeded = executeActionRecords(program->instructions, constantPool,
                                         context, nullptr, registers);
    } catch (...) {
        avm1FunctionReturns.pop_back();
        avm1LocalScopes.pop_back();
        avm1FunctionCallSucceeded = false;
        throw;
    }
    const auto result = avm1FunctionReturns.back().value_or(
        AvmValue(std::monostate{}));
    avm1FunctionReturns.pop_back();
    avm1LocalScopes.pop_back();
    if (!succeeded)
        avm1FunctionCallSucceeded = false;
    return result;
}

namespace {

using Avm1FunctionInvoker = std::function<AvmValue(
    const std::vector<AvmValue> &, const AvmObjectPtr &)>;

AvmCallablePtr makeAvm1FunctionCallable(Avm1FunctionInvoker invokeFunction) {
    return std::make_shared<AvmCallable>(
        [invokeFunction](const std::vector<AvmValue> &arguments) {
            return invokeFunction(arguments, {});
        },
        [invokeFunction](const std::vector<AvmValue> &arguments,
                         const AvmObjectPtr &constructedThis) {
            (void)invokeFunction(arguments, constructedThis);
            return AvmValue(constructedThis);
        }, invokeFunction);
}

} // namespace

void AvmSession::registerAvm1Function(
    const QString &name, const AvmCallablePtr &callable,
    std::vector<AvmValue> &stack,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    if (name.isEmpty()) {
        stack.emplace_back(callable);
    } else if (!avm1LocalScopes.empty()) {
        avm1LocalScopes.back().insert(name, callable);
    } else {
        storeVariable(name, callable);
    }
}

AvmCallablePtr AvmSession::createAvm1DefinedFunction(
    const QString &name, const std::vector<AvmValue> &constantPool,
    QStringList parameters,
    std::shared_ptr<const Avm1Program> bodyProgram) {
    const auto invokeFunction =
        [this, functionName = name, functionConstantPool = constantPool,
         parameters = std::move(parameters), bodyProgram = std::move(bodyProgram)](
            const std::vector<AvmValue> &arguments,
            const AvmObjectPtr &constructedThis) -> AvmValue {
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1"))
                Logger::global().scoped("avm1.function").debug(
                    "enter " + functionName.toStdString() + " arguments=" +
                    std::to_string(arguments.size()) + " actions=" +
                    std::to_string(bodyProgram->instructions.size()));
            return executeAvm1FunctionBody(
                bodyProgram, functionConstantPool, {}, nullptr, constructedThis,
                [&] {
                    for (qsizetype index = 0; index < parameters.size(); ++index)
                        avm1LocalScopes.back().insert(
                            parameters[index], size_t(index) < arguments.size()
                                                   ? arguments[size_t(index)]
                                                   : AvmValue(std::monostate{}));
                });
        };
    return makeAvm1FunctionCallable(invokeFunction);
}

AvmCallablePtr AvmSession::createAvm1DefinedFunction2(
    const QString &name, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &target, uint8_t registerCount, uint16_t flags,
    std::vector<QPair<uint8_t, QString>> parameters,
    std::shared_ptr<const Avm1Program> bodyProgram) {
    const auto invokeFunction =
        [this, functionName = name, functionConstantPool = constantPool, target,
         registerCount, flags, parameters = std::move(parameters),
         bodyProgram = std::move(bodyProgram)](
            const std::vector<AvmValue> &arguments,
            const AvmObjectPtr &constructedThis) -> AvmValue {
            std::vector<AvmValue> functionRegisters(size_t(registerCount) + 1);
            const auto result = executeAvm1FunctionBody(
                bodyProgram, functionConstantPool, target, &functionRegisters,
                constructedThis, [&] {
                    for (size_t index = 0; index < parameters.size(); ++index) {
                        const auto value = index < arguments.size()
                                               ? arguments[index]
                                               : AvmValue(std::monostate{});
                        const auto registerIndex = parameters[index].first;
                        if (registerIndex)
                            functionRegisters[registerIndex] = value;
                        else
                            avm1LocalScopes.back().insert(parameters[index].second,
                                                          value);
                    }
                    size_t preload = 1;
                    if (flags & 0x0001)
                        functionRegisters[preload++] = (flags & 0x0002)
                            ? AvmValue(std::monostate{})
                            : constructedThis
                                  ? AvmValue(constructedThis)
                                  : (avm1ExecutionTarget ? AvmValue(avm1ExecutionTarget)
                                                         : AvmValue(avm1Root));
                    if (flags & 0x0040)
                        functionRegisters[preload++] = avm1Root
                                                   ? AvmValue(avm1Root)
                                                   : AvmValue(std::monostate{});
                });
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1"))
                Logger::global().scoped("avm1.function").debug(
                    "returned from DefineFunction2 " +
                    functionName.toStdString() + " actions=" +
                    std::to_string(bodyProgram->instructions.size()));
            return result;
        };
    return makeAvm1FunctionCallable(invokeFunction);
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1FunctionDefinitionFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &executionTarget,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (record.opcode) {
    case 0x9b:
        return executeAvm1DefineFunctionFallback(
            record, payload, stack, constantPool,
            resolveProgram, storeVariable);
    case 0x8e:
        return executeAvm1DefineFunction2Fallback(
            record, payload, stack, constantPool, executionTarget,
            resolveProgram, storeVariable);
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

namespace {

struct Avm1FunctionDefinition {
    QString name;
    QStringList parameters;
    QByteArray code;
};

std::optional<Avm1FunctionDefinition> parseAvm1FunctionDefinition(
    const QByteArray &payload, uint8_t swfVersion) {
    qsizetype cursor = 0;
    const auto readString = [&payload, &cursor, swfVersion]() {
        const auto end = payload.indexOf('\0', cursor);
        if (end < 0)
            throw std::runtime_error("Malformed AVM1 function string");
        const auto result = decodeSwfText(payload.constData() + cursor,
                                          end - cursor, swfVersion);
        cursor = end + 1;
        return result;
    };
    const auto readU16 = [&payload, &cursor]() {
        if (cursor + 2 > payload.size())
            throw std::runtime_error("Truncated AVM1 function metadata");
        const auto result = uint16_t(uint8_t(payload[cursor])) |
                            (uint16_t(uint8_t(payload[cursor + 1])) << 8);
        cursor += 2;
        return result;
    };
    const auto name = readString();
    const auto parameterCount = readU16();
    QStringList parameters;
    parameters.reserve(parameterCount);
    for (uint16_t parameter = 0; parameter < parameterCount; ++parameter)
        parameters.push_back(readString());
    const auto codeSize = readU16();
    if (cursor + codeSize != payload.size())
        return std::nullopt;
    return Avm1FunctionDefinition{name, std::move(parameters),
                                  payload.mid(cursor, codeSize)};
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1DefineFunctionFallback(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    // DefineFunction
    auto definition = parseAvm1FunctionDefinition(payload, record.swfVersion);
    if (!definition)
        return Avm1ActionGroupResult::Fail;
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        // Function activations use at least SWF 5 semantics, even when a
        // hand-authored SWF 4 action stream contains DefineFunction.
        bodyProgram = resolveProgram(definition->code, std::max<uint8_t>(5, record.swfVersion));
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.function").debug(
            std::string("rejected DefineFunction body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1"))
        Logger::global().scoped("avm1.function").debug(
            "defined " + definition->name.toStdString() + " parameters=" +
            std::to_string(definition->parameters.size()) + " actions=" +
            std::to_string(bodyProgram->instructions.size()) + " constants=" +
            std::to_string(constantPool.size()));
    const auto functionName = definition->name;
    const auto callable = createAvm1DefinedFunction(
        functionName, constantPool, std::move(definition->parameters),
        std::move(bodyProgram));
    registerAvm1Function(functionName, callable, stack, storeVariable);
    return Avm1ActionGroupResult::Continue;
}

namespace {

struct Avm1Function2Parameter {
    uint8_t registerIndex = 0;
    QString name;
};

struct Avm1Function2Definition {
    QString name;
    uint8_t registerCount = 0;
    uint16_t flags = 0;
    std::vector<Avm1Function2Parameter> parameters;
    QByteArray code;
};

std::optional<Avm1Function2Definition> parseAvm1Function2Definition(
    const QByteArray &payload, uint8_t swfVersion) {
    qsizetype cursor = 0;
    const auto readString = [&payload, &cursor, swfVersion]() {
        const auto end = payload.indexOf('\0', cursor);
        if (end < 0)
            throw std::runtime_error("Malformed AVM1 Function2 string");
        const auto result = decodeSwfText(payload.constData() + cursor,
                                          end - cursor, swfVersion);
        cursor = end + 1;
        return result;
    };
    const auto readU8 = [&payload, &cursor]() {
        if (cursor >= payload.size())
            throw std::runtime_error("Truncated AVM1 Function2 metadata");
        return uint8_t(payload[cursor++]);
    };
    const auto readU16 = [&payload, &cursor]() {
        if (cursor + 2 > payload.size())
            throw std::runtime_error("Truncated AVM1 Function2 metadata");
        const auto result = uint16_t(uint8_t(payload[cursor])) |
                            (uint16_t(uint8_t(payload[cursor + 1])) << 8);
        cursor += 2;
        return result;
    };

    Avm1Function2Definition definition;
    definition.name = readString();
    const auto parameterCount = readU16();
    definition.registerCount = readU8();
    definition.flags = readU16();
    constexpr uint16_t supportedFlags = 0x0001 | 0x0002 | 0x0008 | 0x0020 | 0x0040;
    if (definition.flags & ~supportedFlags) {
        Logger::global().scoped("avm1.function").debug(
            "unsupported DefineFunction2 preload/suppress flags " +
            std::to_string(definition.flags));
        return std::nullopt;
    }
    const auto preloadCount = int(bool(definition.flags & 0x0001)) +
                              int(bool(definition.flags & 0x0040));
    if (preloadCount > definition.registerCount) {
        Logger::global().scoped("avm1.function").debug(
            "DefineFunction2 PreloadRootFlag needs register 1");
        return std::nullopt;
    }
    definition.parameters.reserve(parameterCount);
    for (uint16_t parameter = 0; parameter < parameterCount; ++parameter) {
        Avm1Function2Parameter entry;
        entry.registerIndex = readU8();
        entry.name = readString();
        if (entry.registerIndex > definition.registerCount) {
            Logger::global().scoped("avm1.function").debug(
                "DefineFunction2 parameter register exceeds RegisterCount");
            return std::nullopt;
        }
        definition.parameters.push_back(std::move(entry));
    }
    const auto codeSize = readU16();
    if (cursor + codeSize != payload.size())
        return std::nullopt;
    definition.code = payload.mid(cursor, codeSize);
    return definition;
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1DefineFunction2Fallback(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &executionTarget,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    auto definition = parseAvm1Function2Definition(payload, record.swfVersion);
    if (!definition)
        return Avm1ActionGroupResult::Fail;
    const auto functionName = definition->name;
    const auto registerCount = definition->registerCount;
    const auto flags = definition->flags;
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        bodyProgram = resolveProgram(definition->code, std::max<uint8_t>(5, record.swfVersion));
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.function").debug(
            std::string("rejected DefineFunction2 body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    std::vector<QPair<uint8_t, QString>> parameters;
    parameters.reserve(definition->parameters.size());
    for (auto &parameter : definition->parameters)
        parameters.emplace_back(parameter.registerIndex,
                                std::move(parameter.name));
    const auto callable = createAvm1DefinedFunction2(
        functionName, constantPool, executionTarget, registerCount, flags,
        std::move(parameters), std::move(bodyProgram));
    registerAvm1Function(functionName, callable, stack, storeVariable);
    return Avm1ActionGroupResult::Continue;

}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1WithFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool, const AvmObjectPtr &executionTarget,
    const std::function<AvmValue()> &pop,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (record.opcode != 0x94)
        return Avm1ActionGroupResult::Unhandled;
    if (payload.size() < 2)
        return Avm1ActionGroupResult::Fail;
    const auto codeSize = uint16_t(uint8_t(payload[0])) |
                          (uint16_t(uint8_t(payload[1])) << 8);
    if (qsizetype(codeSize) + 2 != payload.size())
        return Avm1ActionGroupResult::Fail;
    const auto scopeValue = pop();
    if (std::holds_alternative<std::monostate>(scopeValue) ||
        std::holds_alternative<std::nullptr_t>(scopeValue))
        return Avm1ActionGroupResult::Continue;
    const auto scopeObject = std::get_if<AvmObjectPtr>(&scopeValue);
    AvmObjectPtr boxedScope = scopeObject && *scopeObject
                                  ? *scopeObject
                                  : std::make_shared<AvmObject>();
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        bodyProgram = resolveProgram(payload.mid(2, codeSize), record.swfVersion);
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.with").debug(
            std::string("rejected ActionWith body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    avm1WithScopes.push_back(std::move(boxedScope));
    bool succeeded = false;
    try {
        succeeded = executeActionRecords(bodyProgram->instructions, constantPool,
                                         executionTarget, &stack, &registers,
                                         &constantPool);
    } catch (...) {
        avm1WithScopes.pop_back();
        throw;
    }
    avm1WithScopes.pop_back();
    return succeeded ? Avm1ActionGroupResult::Continue
                     : Avm1ActionGroupResult::Fail;
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1DisplayListFallbackGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
    case 0x24:
        return executeAvm1CloneSpriteFallback(payload, stack, pop, resolveTarget);
    case 0x25:
        return executeAvm1RemoveSpriteFallback(payload, stack, pop, resolveTarget);
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

} // namespace nsr
