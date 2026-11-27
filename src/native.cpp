#include "abc.h"
#include "avm2.h"
#include "logger.h"
#include <cmath>
#include <algorithm>
#include <array>
#include <limits>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/TargetSelect.h>
#include <map>
#include <mutex>
namespace nsr {
QStringList CompileResult::coverageReport() const {
    QStringList report;
    auto keys = rejectionGroups.keys();
    std::sort(keys.begin(), keys.end());
    for (const auto &key : keys)
        report << QString("%1: %2 rejected methods").arg(key).arg(rejectionGroups.value(key));
    return report;
}

struct NumericProgram {
    Method method;
    Body body;
    std::vector<int32_t> ints;
    std::vector<uint32_t> uints;
    std::vector<double> doubles;
};
struct NativeCompiler::Impl {
    std::unique_ptr<llvm::orc::LLJIT> jit;
    struct Entry {
        double (*call)(const double *);
        size_t params;
        size_t minParams;
        bool variadic = false;
    };
    std::map<std::pair<size_t, uint32_t>, Entry> entries;
    std::map<std::pair<size_t, uint32_t>, NumericProgram> interpreted;
    struct GenericProgram {
        Body body;
        size_t runtime = 0;
    };
    std::map<std::pair<size_t, uint32_t>, GenericProgram> generic;
    std::vector<std::unique_ptr<Avm2Interpreter>> fallbackRuntimes;
    // The fallback runtimes reference these ABCs; a deque keeps element
    // addresses stable while compile() repopulates them.
    std::deque<Abc> abcFiles;
};

static int32_t branch(Reader &r) {
    uint32_t value = uint32_t(r.u8()) | (uint32_t(r.u8()) << 8) | (uint32_t(r.u8()) << 16);
    if (value & 0x800000)
        value |= 0xff000000;
    return int32_t(value);
}

static bool numericProgram(const Abc &a, const Body &body) {
    const auto &method = a.methods.at(body.method);
    if ((method.flags & 0x02) || body.locals < method.params.size() + 1)
        return false;
    if ((method.flags & 0x08) && method.optional.size() > method.params.size())
        return false;
    auto result = a.names.at(method.result);
    if (result != "Number" && result != "void")
        return false;
    for (auto p : method.params)
        if (a.names.at(p) != "Number")
            return false;
    Reader r(body.code);
    int stack = 0;
    auto push = [&] { ++stack; };
    auto pop = [&](int count = 1) {
        if (stack < count)
            fail("Operand stack underflow");
        stack -= count;
    };
    while (r.remaining()) {
        if (body.exceptions)
            for (const auto &handler : body.handlers)
                if (uint32_t(r.pos) == handler.target)
                    stack = 1; // handler entry receives the thrown value
        switch (r.u8()) {
        case 0x02:
        case 0x01:
        case 0x09:
            break;
        case 0x26:
        case 0x27:
        case 0x28:
            push();
            break;
        case 0x29:
            pop();
            break;
        case 0x2a:
            pop();
            push();
            push();
            break;
        case 0x2b:
            pop(2);
            push();
            push();
            break;
        case 0x47:
            break;
        case 0x48:
            pop();
            break;
        case 0xa0:
        case 0xa1:
        case 0xa2:
        case 0xa3:
        case 0xa4:
        case 0xb5:
        case 0xb6:
        case 0xb7:
        case 0xb8:
        case 0xb9:
        case 0xab:
        case 0xac:
        case 0xad:
        case 0xae:
        case 0xaf:
        case 0xb0:
            pop(2);
            push();
            break;
        case 0x73:
        case 0x74:
        case 0x75:
        case 0x76:
        case 0x82:
        case 0x83:
        case 0x85:
        case 0x8a:
        case 0x90:
        case 0x91:
        case 0x93:
            pop();
            push();
            break;
        case 0x80:
            r.var(); // coerce's multiname index is an encoded U30
            pop();
            push();
            break;
        case 0x79:
        case 0x7a:
        case 0x7b:
            pop();
            push();
            break;
        case 0x8f:
            r.var();
            pop();
            push();
            break;
        case 0x0c:
        case 0x0d:
        case 0x0e:
        case 0x0f:
            pop(2);
            branch(r);
            break;
        case 0x10:
            branch(r);
            break;
        case 0x11:
        case 0x12:
            pop();
            branch(r);
            break;
        case 0x13:
        case 0x14:
        case 0x15:
        case 0x16:
        case 0x17:
        case 0x18:
        case 0x19:
        case 0x1a:
            pop(2);
            branch(r);
            break;
        case 0x24:
            r.u8();
            push();
            break;
        case 0x25:
            r.var(32);
            push();
            break;
        case 0x2d:
        case 0x2e:
        case 0x2f:
            r.var();
            push();
            break;
        case 0x54:
            r.var();
            push();
            break;
        case 0x62:
            r.var();
            push();
            break;
        case 0x63:
            r.var();
            pop();
            break;
        case 0xf0:
        case 0xf1:
        case 0xf2:
            r.var();
            break;
        case 0xf3:
            break;
        case 0xef:
            r.u8();
            r.var();
            r.u8();
            r.var();
            break;
        case 0xd0:
        case 0xd1:
        case 0xd2:
        case 0xd3:
            push();
            break;
        case 0xd4:
        case 0xd5:
        case 0xd6:
        case 0xd7:
            pop();
            break;
        case 0x30:
            pop();
            break;
        case 0x03:
            pop();
            break;
        default:
            return false;
        }
    }
    return true;
}

static double interpret(const NumericProgram &program, const std::vector<double> &args) {
    const auto &body = program.body;
    const auto &method = program.method;
    const auto minimum = method.params.size() - method.optional.size();
    const auto variadic = (method.flags & (0x01 | 0x04)) != 0;
    if (args.size() < minimum || (!variadic && args.size() > method.params.size()))
        fail("Wrong native argument count");
    std::vector<double> locals(body.locals, 0.), stack;
    for (size_t i = 0; i < args.size(); ++i)
        locals[i + 1] = args[i];
    for (size_t i = args.size(); i < method.params.size(); ++i)
        locals[i + 1] = 0.;
    auto pop = [&]() {
        if (stack.empty())
            fail("Operand stack underflow");
        auto v = stack.back();
        stack.pop_back();
        return v;
    };
    auto get = [&](uint32_t index) {
        if (index >= locals.size())
            fail("Object or uninitialized local register");
        stack.push_back(locals[index]);
    };
    auto truth = [](double value) { return value != 0 && !std::isnan(value); };
    qsizetype pc = 0;
    if (body.code.startsWith(QByteArray::fromHex("d030")))
        pc = 2;
    while (pc < body.code.size()) {
        const auto instructionStart = uint32_t(pc);
        const auto op = uint8_t(body.code[pc++]);
        switch (op) {
        case 0x02:
        case 0x09:
            break;
        case 0x30:
            pop();
            break;
        case 0x03: {
            const auto thrown = pop();
            const Body::Exception *handler = nullptr;
            for (const auto &candidate : body.handlers) {
                if (instructionStart < candidate.from || instructionStart >= candidate.to)
                    continue;
                if (!handler || candidate.to - candidate.from < handler->to - handler->from)
                    handler = &candidate;
            }
            if (!handler)
                fail("Unhandled numeric exception");
            stack.clear();
            stack.push_back(thrown);
            pc = handler->target;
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
            Reader branchReader(body.code.mid(pc, 3));
            const auto offset = branch(branchReader);
            pc += 3;
            auto rhs = pop(), lhs = pop();
            bool take = false;
            if (op == 0x0c)
                take = !(lhs < rhs);
            else if (op == 0x0d)
                take = !(lhs <= rhs);
            else if (op == 0x0e)
                take = !(lhs > rhs);
            else if (op == 0x0f)
                take = !(lhs >= rhs);
            else if (op == 0x13 || op == 0x19)
                take = lhs == rhs;
            else if (op == 0x14 || op == 0x1a)
                take = lhs != rhs;
            else if (op == 0x15)
                take = lhs < rhs;
            else if (op == 0x16)
                take = lhs <= rhs;
            else if (op == 0x17)
                take = lhs > rhs;
            else if (op == 0x18)
                take = lhs >= rhs;
            else
                take = lhs >= rhs;
            if (take)
                pc += offset;
            break;
        }
        case 0x10: {
            Reader branchReader(body.code.mid(pc, 3));
            const auto offset = branch(branchReader);
            pc += 3;
            if (pc > body.code.size())
                fail("Invalid branch");
            pc += offset;
            break;
        }
        case 0x11:
        case 0x12: {
            Reader branchReader(body.code.mid(pc, 3));
            const auto offset = branch(branchReader);
            pc += 3;
            if (truth(pop()) == (op == 0x11))
                pc += offset;
            break;
        }
        case 0x24:
            stack.push_back(double(uint8_t(body.code[pc++])));
            break;
        case 0x25: {
            Reader valueReader(body.code.mid(pc));
            const auto value = valueReader.var(32);
            pc += valueReader.pos;
            stack.push_back(double(int32_t(value)));
            break;
        }
        case 0x26:
            stack.push_back(1);
            break;
        case 0x27:
            stack.push_back(0);
            break;
        case 0x28:
            stack.push_back(std::numeric_limits<double>::quiet_NaN());
            break;
        case 0x29:
            pop();
            break;
        case 0x2a: {
            auto v = pop();
            stack.push_back(v);
            stack.push_back(v);
            break;
        }
        case 0x2b: {
            auto v = pop(), w = pop();
            stack.push_back(v);
            stack.push_back(w);
            break;
        }
        case 0x2d: {
            Reader r(body.code.mid(pc));
            auto i = r.var();
            pc += r.pos;
            if (i >= program.ints.size())
                fail("Invalid integer constant");
            stack.push_back(program.ints[i]);
            break;
        }
        case 0x2e: {
            Reader r(body.code.mid(pc));
            auto i = r.var();
            pc += r.pos;
            if (i >= program.uints.size())
                fail("Invalid unsigned constant");
            stack.push_back(program.uints[i]);
            break;
        }
        case 0x2f: {
            Reader r(body.code.mid(pc));
            auto i = r.var();
            pc += r.pos;
            if (i >= program.doubles.size())
                fail("Invalid double constant");
            stack.push_back(program.doubles[i]);
            break;
        }
        case 0x54: {
            Reader r(body.code.mid(pc));
            r.var();
            pc += r.pos;
            stack.push_back(0.);
            break;
        }
        case 0x62: {
            Reader r(body.code.mid(pc));
            auto i = r.var();
            pc += r.pos;
            get(i);
            break;
        }
        case 0x63: {
            Reader r(body.code.mid(pc));
            auto i = r.var();
            pc += r.pos;
            auto v = pop();
            if (!i || i >= uint32_t(locals.size()))
                fail("Invalid numeric local register");
            locals[i] = v;
            break;
        }
        case 0xd0:
        case 0xd1:
        case 0xd2:
        case 0xd3:
            get(op - 0xd0);
            break;
        case 0xd4:
        case 0xd5:
        case 0xd6:
        case 0xd7: {
            auto v = pop();
            const auto i = uint32_t(op - 0xd4);
            if (!i || i >= uint32_t(locals.size()))
                fail("Invalid numeric local register");
            locals[i] = v;
            break;
        }
        case 0x73:
        case 0x74:
        case 0x75:
        case 0x76:
        case 0x80:
        case 0x82:
        case 0x83:
        case 0x85:
        case 0x8a: {
            auto v = pop();
            stack.push_back(v);
            break;
        }
        case 0x90:
            stack.push_back(-pop());
            break;
        case 0x91: {
            auto v = pop();
            stack.push_back(v + 1);
            break;
        }
        case 0x93: {
            auto v = pop();
            stack.push_back(v - 1);
            break;
        }
        case 0xa0:
        case 0xa1:
        case 0xa2:
        case 0xa3:
        case 0xa4: {
            auto rhs = pop(), lhs = pop();
            if (op == 0xa0)
                stack.push_back(lhs + rhs);
            else if (op == 0xa1)
                stack.push_back(lhs - rhs);
            else if (op == 0xa2)
                stack.push_back(lhs * rhs);
            else if (op == 0xa3)
                stack.push_back(lhs / rhs);
            else
                stack.push_back(std::fmod(lhs, rhs));
            break;
        }
        case 0xb5:
        case 0xb6:
        case 0xb7:
        case 0xb8:
        case 0xb9: {
            Reader contextReader(body.code.mid(pc));
            contextReader.var();
            pc += contextReader.pos;
            auto rhs = pop(), lhs = pop();
            if (op == 0xb5)
                stack.push_back(lhs + rhs);
            else if (op == 0xb6)
                stack.push_back(lhs - rhs);
            else if (op == 0xb7)
                stack.push_back(lhs * rhs);
            else if (op == 0xb8)
                stack.push_back(lhs / rhs);
            else
                stack.push_back(std::fmod(lhs, rhs));
            break;
        }
        case 0xab:
        case 0xac:
        case 0xad:
        case 0xae:
        case 0xaf:
        case 0xb0: {
            auto rhs = pop(), lhs = pop();
            bool v = op == 0xab   ? lhs == rhs
                     : op == 0xac ? lhs == rhs
                     : op == 0xad ? lhs < rhs
                     : op == 0xae ? lhs <= rhs
                     : op == 0xaf ? lhs > rhs
                                  : lhs >= rhs;
            stack.push_back(v);
            break;
        }
        case 0x47:
            if (!stack.empty())
                fail("Invalid void return stack");
            return 0;
        case 0x48: {
            auto value = pop();
            if (!stack.empty())
                fail("Invalid numeric return stack");
            return value;
        }
        case 0xf3:
            break;
        case 0xef: {
            if (pc >= body.code.size())
                fail("Truncated numeric debug instruction");
            ++pc;
            Reader indexReader(body.code.mid(pc));
            indexReader.var();
            pc += indexReader.pos;
            if (pc >= body.code.size())
                fail("Truncated numeric debug register");
            ++pc;
            Reader extraReader(body.code.mid(pc));
            extraReader.var();
            pc += extraReader.pos;
            break;
        }
        default:
            fail(QString("Unsupported interpreted opcode 0x%1").arg(op, 2, 16, QChar('0')));
        }
        if (pc < 0 || pc > body.code.size())
            fail("Invalid branch target");
    }
    fail("Method has no return");
    return 0;
}
static QString llvmError(llvm::Error e) {
    return QString::fromStdString(llvm::toString(std::move(e)));
}
NativeCompiler::NativeCompiler() : impl(std::make_unique<Impl>()) {
    static std::once_flag once;
    std::call_once(once, [] {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
    });
    auto j = llvm::orc::LLJITBuilder().create();
    if (!j)
        fail(llvmError(j.takeError()));
    impl->jit = std::move(*j);
}
NativeCompiler::~NativeCompiler() = default;
static llvm::Function *lower(const Abc &a, const Body &body, llvm::Module &mod,
                             const std::string &name) {
    const auto &m = a.methods.at(body.method);
    if (body.exceptions)
        fail("Exception handling is not implemented");
    // NEED_ACTIVATION describes an optional activation scope. Numeric methods
    // that never access that scope remain valid for the compact native ABI;
    // methods that do use unsupported activation operations will still fall
    // back through the interpreter when lowering encounters them.
    if ((m.flags & 0x08) && m.optional.size() > m.params.size())
        fail("Invalid optional parameter table");
    auto result = a.names.at(m.result);
    if (result != "Number" && result != "void")
        fail("Only Number and void return types are supported");
    for (auto p : m.params)
        if (a.names.at(p) != "Number")
            fail("Only Number parameters are supported");
    if (body.locals < m.params.size() + 1)
        fail("Too few local registers");
    auto &ctx = mod.getContext();
    auto type = llvm::Type::getDoubleTy(ctx);
    auto ft = llvm::FunctionType::get(type, {llvm::PointerType::getUnqual(ctx)}, false);
    auto fn = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, mod);
    try {
        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(ctx, "entry", fn));
        auto constant = [&](double d) -> llvm::Value * { return llvm::ConstantFP::get(type, d); };
        std::vector<llvm::Value *> locals(body.locals, constant(0)), stack;
        for (size_t i = 0; i < m.params.size(); ++i)
            locals[i + 1] = ir.CreateLoad(type, ir.CreateGEP(type, fn->getArg(0), ir.getInt64(i)));
        auto push = [&](llvm::Value *v) {
            if (stack.size() >= body.maxStack)
                fail("Operand stack exceeds max_stack");
            stack.push_back(v);
        };
        auto pop = [&]() {
            if (stack.empty())
                fail("Operand stack underflow");
            auto v = stack.back();
            stack.pop_back();
            return v;
        };
        auto get = [&](uint32_t i) {
            if (i >= locals.size() || !locals[i])
                fail("Object or uninitialized local register");
            push(locals[i]);
        };
        auto set = [&](uint32_t i) {
            if (i == 0 || i >= locals.size())
                fail("Invalid numeric local register");
            locals[i] = pop();
        };
        Reader r(body.code);
        bool returned = false;
        // A pure numeric method may establish a receiver scope that it never reads.
        // Any actual scope access remains unsupported and rejects the entire method.
        if (body.code.startsWith(QByteArray::fromHex("d030"))) {
            if (body.maxScope <= body.scope || body.maxStack < 1)
                fail("Invalid receiver scope preamble");
            r.pos = 2;
        }
        while (r.remaining()) {
            auto offset = r.pos;
            auto op = r.u8();
            switch (op) {
            case 0x02:
            case 0x09:
                break;
            case 0x24:
                push(constant(r.u8()));
                break;
            case 0x25:
                push(constant(int32_t(r.var(32))));
                break;
            case 0x26:
                push(constant(1));
                break;
            case 0x27:
                push(constant(0));
                break;
            case 0x28:
                push(constant(std::numeric_limits<double>::quiet_NaN()));
                break;
            case 0x29:
                pop();
                break;
            case 0x2a: {
                auto v = pop();
                push(v);
                push(v);
                break;
            }
            case 0x2b: {
                auto v = pop(), w = pop();
                push(v);
                push(w);
                break;
            }
            case 0x2d: {
                auto i = r.var();
                if (i >= a.ints.size())
                    fail("Invalid integer constant");
                push(constant(a.ints[i]));
                break;
            }
            case 0x2e: {
                auto i = r.var();
                if (i >= a.uints.size())
                    fail("Invalid unsigned constant");
                push(constant(a.uints[i]));
                break;
            }
            case 0x2f: {
                auto i = r.var();
                if (i >= a.doubles.size())
                    fail("Invalid double constant");
                push(constant(a.doubles[i]));
                break;
            }
            case 0x62:
                get(r.var());
                break;
            case 0x63:
                set(r.var());
                break;
            case 0xd0:
            case 0xd1:
            case 0xd2:
            case 0xd3:
                get(op - 0xd0);
                break;
            case 0xd4:
            case 0xd5:
            case 0xd6:
            case 0xd7:
                set(op - 0xd4);
                break;
            case 0x73:   // convert_i
            case 0x74:   // convert_u
            case 0x75:   // convert_d
            case 0x76:   // convert_b
            case 0x82:   // coerce_a
            case 0x83:   // coerce_i
            case 0x85:   // coerce_s
        case 0x8a: { // coerce_o
                auto v = pop();
                push(v);
            break;
        } // numeric values already represented as double
        case 0x80: { // coerce
            r.var(); // multiname index
            auto v = pop();
            push(v);
            break;
        }
        case 0x79:
        case 0x7a:
        case 0x7b:
            push(pop());
            break;
        case 0x8f: {
            r.var();
            push(ir.CreateFNeg(pop()));
            break;
        }
            case 0x90:
                push(ir.CreateFNeg(pop()));
                break;
            case 0x91:
                push(ir.CreateFAdd(pop(), constant(1)));
                break;
            case 0x93:
                push(ir.CreateFSub(pop(), constant(1)));
                break;
            case 0x9a:
            case 0x9b:
            case 0x9c:
            case 0x9d:
            case 0x9e:
            case 0x9f:
            case 0xa0:
            case 0xa1:
            case 0xa2:
            case 0xa3:
            case 0xa4: {
                auto rhs = pop(), lhs = pop();
                if (op == 0x9a || op == 0x9e || op == 0xa0)
                    push(ir.CreateFAdd(lhs, rhs));
                else if (op == 0x9b || op == 0xa1 || op == 0x9f)
                    push(ir.CreateFSub(lhs, rhs));
                else if (op == 0x9c || op == 0xa2)
                    push(ir.CreateFMul(lhs, rhs));
                else if (op == 0x9d || op == 0xa3)
                    push(ir.CreateFDiv(lhs, rhs));
                else
                    push(ir.CreateFRem(lhs, rhs));
                break;
            }
            case 0xab:   // equals
            case 0xac:   // strict equals for numeric values
            case 0xad:   // less than
            case 0xae:   // less than or equal
            case 0xaf:   // greater than
            case 0xb0: { // greater than or equal
                auto rhs = pop(), lhs = pop();
                auto predicate = llvm::CmpInst::FCMP_OEQ;
                if (op == 0xad)
                    predicate = llvm::CmpInst::FCMP_OLT;
                else if (op == 0xae)
                    predicate = llvm::CmpInst::FCMP_OLE;
                else if (op == 0xaf)
                    predicate = llvm::CmpInst::FCMP_OGT;
                else if (op == 0xb0)
                    predicate = llvm::CmpInst::FCMP_OGE;
                push(ir.CreateUIToFP(ir.CreateFCmp(predicate, lhs, rhs), type));
                break;
            }
            case 0x47:
                if (result != "void" || !stack.empty())
                    fail("Invalid void return");
                ir.CreateRet(constant(0));
                returned = true;
                break;
            case 0x48: {
                if (result != "Number")
                    fail("Invalid numeric return");
                auto v = pop();
                if (!stack.empty())
                    fail("Nonempty return stack");
                ir.CreateRet(v);
                returned = true;
                break;
            }
            case 0x01: // bkpt (debugger hint)
                break;
            case 0xef:
                r.u8();
                r.var();
                r.u8();
                r.var();
                break;
            default:
                fail(QString("Unsupported opcode 0x%1 at byte %2")
                         .arg(op, 2, 16, QChar('0'))
                         .arg(offset));
            }
            if (returned) {
                if (r.remaining())
                    fail("Instructions after return are not yet supported");
                break;
            }
        }
        if (!returned)
            fail("Method has no return");
        if (llvm::verifyFunction(*fn))
            fail("Native IR verification failed");
        return fn;
    } catch (...) {
        fn->eraseFromParent();
        throw;
    }
}
CompileResult NativeCompiler::compile(const std::vector<Abc> &files) {
    auto logger = Logger::global().scoped("avm2.compiler");
    // Each compiler belongs to one load. Never reuse code across open/restart/restore.
    if (!impl->entries.empty())
        fail("Compiler already contains code; create a fresh compiler");
    auto context = std::make_unique<llvm::LLVMContext>();
    auto module = std::make_unique<llvm::Module>("swf-session", *context);
    module->setDataLayout(impl->jit->getDataLayout());
    CompileResult result;
    impl->fallbackRuntimes.clear();
    // Own the ABCs here: callers often pass a temporary batch
    // (compile({abc})), and the runtimes keep references into them.
    impl->abcFiles.assign(files.begin(), files.end());
    impl->fallbackRuntimes.reserve(files.size());
    for (auto &file : impl->abcFiles)
        impl->fallbackRuntimes.push_back(std::make_unique<Avm2Interpreter>(file));
    std::vector<std::tuple<size_t, uint32_t, std::string, size_t, size_t>> symbols;
    for (size_t index = 0; index < files.size(); ++index) {
        auto &a = files[index];
        for (auto &body : a.bodies) {
            auto symbol = "abc_" + std::to_string(index) + "_method_" + std::to_string(body.method);
            try {
                lower(a, body, *module, symbol);
                const auto &method = a.methods.at(body.method);
                symbols.emplace_back(index, body.method, symbol, method.params.size(),
                                     method.params.size() - method.optional.size());
                ++result.compiled;
            } catch (const std::exception &e) {
                bool canInterpret = false;
                try {
                    canInterpret = numericProgram(a, body);
                } catch (...) {
                    canInterpret = false;
                }
                if (canInterpret) {
                    impl->interpreted[{index, body.method}] = {a.methods.at(body.method), body,
                                                               a.ints, a.uints, a.doubles};
                    ++result.interpreted;
                    continue;
                }
                // Native lowering intentionally accepts only the compact
                // numeric ABI. Keep object, void, and other typed methods
                // executable through the full AVM2 interpreter instead of
                // treating a type mismatch as an unavailable method.
                const auto &method = a.methods.at(body.method);
                const auto reason = QString::fromUtf8(e.what());
                // Exception tables are fully handled by the bounded AVM2
                // interpreter, while native lowering intentionally has no
                // landing-pad ABI. Preserve valid methods through generic
                // interpretation instead of counting them as rejected.
                const auto interpreterOnlyReason =
                    reason.contains("Exception handling is not implemented");
                const auto nonNumericType = [&](uint32_t type) {
                    return type >= a.names.size() || a.names[type] != "Number";
                };
                // LLVM lowering does not need to model arbitrary control-flow
                // edges. The interpreter already implements signed jump
                // offsets, so route opcode 0x10 methods there rather than
                // rejecting otherwise valid Bubble Tanks control flow.
                const auto interpretedOpcode =
                    reason.contains("Unsupported opcode 0x40") ||
                    reason.contains("Unsupported interpreted opcode 0x40") ||
                    reason.contains("Unsupported opcode 0x9b") ||
                    reason.contains("Unsupported interpreted opcode 0x9b") ||
                    reason.contains("Unsupported opcode 0x9c") ||
                    reason.contains("Unsupported interpreted opcode 0x9c") ||
                    reason.contains("Unsupported opcode 0x9d") ||
                    reason.contains("Unsupported interpreted opcode 0x9d") ||
                    reason.contains("Unsupported opcode 0x9e") ||
                    reason.contains("Unsupported interpreted opcode 0x9e") ||
                                               reason.contains("Unsupported opcode 0x9f") ||
                                               reason.contains("Unsupported interpreted opcode 0x9f") ||
                                               reason.contains("Unsupported opcode 0x96") ||
                                               reason.contains("Unsupported interpreted opcode 0x96") ||
                    reason.contains("Unsupported opcode 0x10") ||
                    reason.contains("Unsupported interpreted opcode 0x10") ||
                    reason.contains("Unsupported opcode 0x12") ||
                    reason.contains("Unsupported interpreted opcode 0x12") ||
                    reason.contains("Unsupported opcode 0x13") ||
                    reason.contains("Unsupported interpreted opcode 0x13") ||
                    reason.contains("Unsupported opcode 0x14") ||
                    reason.contains("Unsupported interpreted opcode 0x14") ||
                                               reason.contains("Unsupported opcode 0x20") ||
                                               reason.contains("Unsupported opcode 0x21") ||
                                               reason.contains("Unsupported opcode 0x03") ||
                                               reason.contains("Unsupported opcode 0x04") ||
                                               reason.contains("Unsupported opcode 0x05") ||
                                               reason.contains("Unsupported opcode 0x06") ||
                                               reason.contains("Unsupported opcode 0x08") ||
                                               reason.contains("Unsupported opcode 0x07") ||
                                               reason.contains("Unsupported opcode 0x0b") ||
                                               reason.contains("Unsupported opcode 0x0a") ||
                                               reason.contains("Unsupported opcode 0x0c") ||
                                               reason.contains("Unsupported opcode 0x0d") ||
                                               reason.contains("Unsupported opcode 0x0e") ||
                                               reason.contains("Unsupported opcode 0x1e") ||
                                               reason.contains("Unsupported opcode 0x23") ||
                                               reason.contains("Unsupported opcode 0x2c") ||
                                               reason.contains("Unsupported opcode 0x33") ||
                                               reason.contains("Unsupported opcode 0x38") ||
                                               reason.contains("Unsupported opcode 0x39") ||
                                               reason.contains("Unsupported opcode 0x3a") ||
                                               reason.contains("Unsupported opcode 0x3d") ||
                                               reason.contains("Unsupported opcode 0x3e") ||
                                               reason.contains("Unsupported opcode 0xa5") ||
                                               reason.contains("Unsupported opcode 0xa6") ||
                                               reason.contains("Unsupported opcode 0xa8") ||
                                               reason.contains("Unsupported opcode 0xa9") ||
                                               reason.contains("Unsupported opcode 0xaa") ||
                                               reason.contains("Unsupported opcode 0x5e") ||
                                               reason.contains("Unsupported opcode 0x5a") ||
                                               reason.contains("Unsupported opcode 0xef") ||
                                               reason.contains("Unsupported opcode 0x79") ||
                                               reason.contains("Unsupported opcode 0x7a") ||
                                               reason.contains("Unsupported opcode 0x7b") ||
                                               reason.contains("Unsupported opcode 0x54") ||
                                               reason.contains("Unsupported opcode 0xf0") ||
                                               reason.contains("Unsupported opcode 0xf1") ||
                                               reason.contains("Unsupported opcode 0xf2") ||
                                               reason.contains("Unsupported opcode 0xf3") ||
                                               reason.contains("Unsupported opcode 0x8f") ||
                                               reason.contains("Unsupported opcode 0x8a") ||
                                               reason.contains("Unsupported interpreted opcode 0x8a") ||
                                               reason.contains("Unsupported opcode 0xb5") ||
                                               reason.contains("Unsupported opcode 0xb6") ||
                                               reason.contains("Unsupported opcode 0xb7") ||
                                               reason.contains("Unsupported opcode 0xb8") ||
                                               reason.contains("Unsupported opcode 0xb9") ||
                                               reason.contains("Unsupported opcode 0x46") ||
                                               reason.contains("Unsupported opcode 0x4c") ||
                                               reason.contains("Unsupported opcode 0x4f") ||
                                               reason.contains("Unsupported opcode 0x5d") ||
                                               reason.contains("Unsupported opcode 0x60") ||
                                               reason.contains("Unsupported opcode 0x66") ||
                                               reason.contains("Unsupported opcode 0x92") ||
                                               reason.contains("Unsupported interpreted opcode 0x92") ||
                                               reason.contains("Unsupported opcode 0xeb") ||
                                               reason.contains("Unsupported interpreted opcode 0xeb") ||
                                               reason.contains("Unsupported opcode 0xed") ||
                                               reason.contains("Unsupported interpreted opcode 0xed") ||
                                               reason.contains("Unsupported opcode 0xa7") ||
                                               reason.contains("Unsupported interpreted opcode 0xa7") ||
                                               reason.contains("Unsupported opcode 0xf5") ||
                                               reason.contains("Unsupported interpreted opcode 0xf5");
                // Keep the fallback matrix aligned with the interpreter's
                // implemented opcode cases. These operations are valid AVM2
                // but are intentionally outside the compact LLVM lowering.
                static constexpr auto interpreterOnly = {
                    0x04, 0x05, 0x06, 0x07, 0x08, 0x0a, 0x0b, 0x1b, 0x1c, 0x1d,
                    0x1f, 0x20, 0x21, 0x22, 0x23, 0x2c, 0x32, 0x33, 0x35, 0x38,
                    0x39, 0x3a, 0x3b, 0x3d, 0x40, 0x41, 0x42, 0x45, 0x49, 0x4a,
                    0x4e, 0x55, 0x56, 0x57, 0x58, 0x5a, 0x5b, 0x5d, 0x5e, 0x60, 0x61,
                    0x64, 0x65, 0x68, 0x6a, 0x6c, 0x6d, 0x6e, 0x6f, 0x77, 0x86,
                    0x8a, 0x92, 0x94, 0xea, 0xeb, 0xed, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
                    0x11, 0x12,
                    0xd8, 0xd9, 0xdb, 0xdc, 0xdd, 0xde, 0xdf, 0xe2, 0xe3, 0xe4, 0xe5,
                    0xe6, 0x67, 0x78, 0x87, 0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x88,
                    0x89, 0x69, 0x6b, 0x43, 0x44, 0x5f, 0x53, 0x50, 0x51, 0x52, 0xe0,
                    0xe1, 0xe7, 0x31, 0x34, 0x36, 0x37, 0x3c, 0x3e, 0xb1, 0xb2, 0xb3, 0xe8,
                    0xe9, 0xea, 0xef, 0xf0, 0xf1, 0xf2, 0xf3, 0x8f, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0x79, 0x7a, 0x7b, 0x54, 0x5c, 0x59, 0x95, 0x4b, 0x4d};
                bool interpreterOnlyOpcode = false;
                const auto opcodeMarkerPos = reason.indexOf("opcode 0x");
                if (opcodeMarkerPos >= 0) {
                    bool ok = false;
                    const auto opcode = reason.mid(opcodeMarkerPos + 9, 2).toUInt(&ok, 16);
                    interpreterOnlyOpcode = ok && std::find(interpreterOnly.begin(),
                                                            interpreterOnly.end(), opcode) !=
                                                   interpreterOnly.end();
                }
                if (interpreterOnlyReason || interpretedOpcode || interpreterOnlyOpcode || nonNumericType(method.result) ||
                    std::any_of(method.params.cbegin(), method.params.cend(), nonNumericType)) {
                    impl->generic[{index, body.method}] = {body, index};
                    ++result.interpreted;
                    continue;
                }
                ++result.rejected;
                auto opcodeGroup = QString();
                const auto opcodeMarker = QStringLiteral("Unsupported AVM2 opcode 0x");
                const auto opcodeAt = reason.indexOf(opcodeMarker);
                if (opcodeAt >= 0)
                    opcodeGroup = "opcode:0x" +
                                  reason.mid(opcodeAt + opcodeMarker.size(), 2).toUpper();
                const auto className = [&] {
                    for (const auto &klass : a.classInfo) {
                        if (klass.instanceInitializer == body.method ||
                            klass.classInitializer == body.method)
                            return klass.name;
                        for (const auto &trait : klass.instanceTraits)
                            if (trait.value == body.method)
                                return klass.name;
                        for (const auto &trait : klass.classTraits)
                            if (trait.value == body.method)
                                return klass.name;
                    }
                    const auto methodName = a.methods.at(body.method).name;
                    const auto separator = methodName.indexOf("::");
                    return separator > 0 ? methodName.left(separator) : QString("global");
                }();
                ++result.rejectionGroups[opcodeGroup.isEmpty() ? "error:" +
                                                                     reason.section(' ', 0, 2)
                                                                   : opcodeGroup];
                ++result.rejectionGroups["class:" +
                                          (className.isEmpty() ? QString("global") : className)];
                if (result.diagnostics.size() < 200)
                    result.diagnostics << QString("ABC %1, method %2 (%3): %4")
                                              .arg(index)
                                              .arg(body.method)
                                              .arg(a.methods.at(body.method).name,
                                                   reason);
            }
        }
    }
    if (auto err = impl->jit->addIRModule(
            llvm::orc::ThreadSafeModule(std::move(module), std::move(context))))
        fail(llvmError(std::move(err)));
    for (auto &[index, method, symbol, params, minParams] : symbols) {
        auto address = impl->jit->lookup(symbol);
        if (!address)
            fail(llvmError(address.takeError()));
        const auto &metadata = files[index].methods.at(method);
        impl->entries[{index, method}] = {address->toPtr<double (*)(const double *)>(), params,
                                          minParams,
                                          (metadata.flags & (0x01 | 0x04)) != 0};
    }
    logger.info("compiled=" + std::to_string(result.compiled) +
                " interpreted=" + std::to_string(result.interpreted) +
                " rejected=" + std::to_string(result.rejected));
    for (const auto &line : result.coverageReport())
        logger.debug(line.toStdString());
    return result;
}
bool NativeCompiler::contains(size_t a, uint32_t m) const {
    return impl->entries.count({a, m}) || impl->interpreted.count({a, m}) ||
           impl->generic.count({a, m});
}
AvmValue NativeCompiler::invokeValue(size_t a, uint32_t m, const std::vector<AvmValue> &args) const {
    if (auto generic = impl->generic.find({a, m}); generic != impl->generic.end()) {
        if (generic->second.runtime >= impl->fallbackRuntimes.size())
            fail("AVM2 fallback runtime is unavailable");
        return impl->fallbackRuntimes[generic->second.runtime]->run(generic->second.body, args);
    }
    if (auto interpreted = impl->interpreted.find({a, m}); interpreted != impl->interpreted.end())
        return interpret(interpreted->second, [&] {
            std::vector<double> numeric;
            numeric.reserve(args.size());
            for (const auto &arg : args)
                numeric.push_back(avmNumber(arg));
            return numeric;
        }());
    auto it = impl->entries.find({a, m});
    if (it == impl->entries.end())
        fail("Method has not been compiled");
    if (args.size() < it->second.minParams ||
        (!it->second.variadic && args.size() > it->second.params))
        fail("Wrong native argument count");
    std::vector<double> numeric;
    numeric.reserve(args.size());
    for (const auto &arg : args)
        numeric.push_back(avmNumber(arg));
    // Variadic entries receive more arguments than the declared parameter
    // count; the buffer must hold the wider of the two or the copy overruns.
    std::vector<double> padded(std::max(size_t(it->second.params), numeric.size()), 0.);
    std::copy(numeric.begin(), numeric.end(), padded.begin());
    return it->second.call(padded.data());
}
double NativeCompiler::invoke(size_t a, uint32_t m, const std::vector<double> &args) const {
    std::vector<AvmValue> values;
    values.reserve(args.size());
    for (const auto value : args)
        values.emplace_back(value);
    return avmNumber(invokeValue(a, m, values));
}
} // namespace nsr
