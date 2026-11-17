#include "abc.h"
#include "logger.h"
#include <limits>
namespace nsr {
static void traits(Reader &r, bool &hasTraits, const std::vector<QString> *names = nullptr,
                   std::vector<QString> *collected = nullptr,
                   std::vector<Trait> *detailed = nullptr) {
    auto count = r.count();
    hasTraits |= count != 0;
    while (count--) {
        auto traitName = r.var();
        if (collected && names && traitName < names->size())
            collected->push_back(names->at(traitName));
        auto flags = r.u8();
        Trait trait;
        trait.name = names && traitName < names->size() ? names->at(traitName) : QString();
        trait.kind = flags & 15;
        switch (flags & 15) {
        case 0:
        case 6:
            trait.slot = r.var();
            trait.type = r.var();
            trait.value = r.var();
            if (trait.value)
                trait.valueKind = r.u8();
            break;
        case 1:
        case 2:
        case 3:
            r.var();
            trait.value = r.var();
            break;
        case 4:
        case 5:
            trait.slot = r.var();
            trait.value = r.var();
            break;
        default:
            fail("Unknown ABC trait");
        }
        if (flags & 64) {
            auto n = r.count();
            while (n--)
                r.var();
        }
        if (detailed)
            detailed->push_back(std::move(trait));
    }
}
Abc Abc::parse(const QByteArray &bytes, const QString &label) {
    Logger::global().scoped("avm2.abc").debug("parsing " + label.toStdString());
    Reader r(bytes);
    Abc a;
    a.name = label;
    a.minor = r.u16();
    a.major = r.u16();
    if (a.major != 46 || a.minor > 17)
        fail("Unsupported ABC version");
    for (uint32_t i = 1, n = r.count(); i < n; ++i)
        a.ints.push_back(int32_t(r.var(32)));
    for (uint32_t i = 1, n = r.count(); i < n; ++i)
        a.uints.push_back(r.var(32));
    a.doubles[0] = std::numeric_limits<double>::quiet_NaN();
    for (uint32_t i = 1, n = r.count(); i < n; ++i)
        a.doubles.push_back(r.f64());
    for (uint32_t i = 1, n = r.count(); i < n; ++i)
        a.strings.push_back(r.string());
    std::vector<QString> spaces{QString()};
    for (uint32_t i = 1, n = r.count(); i < n; ++i) {
        auto kind = r.u8();
        if (kind != 5 && kind != 8 && (kind < 22 || kind > 26))
            fail("Invalid namespace kind");
        auto s = r.var();
        if (s >= a.strings.size())
            fail("Namespace string out of bounds");
        spaces.push_back(a.strings[s]);
    }
    for (uint32_t i = 1, n = r.count(); i < n; ++i) {
        auto m = r.count();
        while (m--) {
            if (r.var() >= spaces.size())
                fail("Namespace index out of bounds");
        }
    }
    for (uint32_t i = 1, n = r.count(); i < n; ++i) {
        auto kind = r.u8();
        uint32_t str = 0, ns = 0;
        switch (kind) {
        case 7:
        case 13:
            ns = r.var();
            str = r.var();
            break;
        case 9:
        case 14:
            str = r.var();
            r.var();
            break;
        case 15:
        case 16:
            str = r.var();
            break;
        case 17:
        case 18:
            break;
        case 27:
        case 28:
            r.var();
            break;
        case 29: {
            r.var();
            auto k = r.count();
            while (k--)
                r.var();
            break;
        }
        default:
            fail("Unknown ABC multiname");
        }
        if (str >= a.strings.size() || ns >= spaces.size())
            fail("Multiname index out of bounds");
        a.names.push_back(spaces[ns].isEmpty() ? a.strings[str]
                                               : spaces[ns] + "::" + a.strings[str]);
    }
    for (uint32_t i = 0, n = r.count(); i < n; ++i) {
        Method m;
        auto pc = r.count();
        m.result = r.var();
        if (m.result >= a.names.size())
            fail("Invalid return type");
        while (pc--) {
            auto p = r.var();
            if (p >= a.names.size())
                fail("Invalid parameter type");
            m.params.push_back(p);
        }
        auto name = r.var();
        if (name >= a.strings.size())
            fail("Invalid method name");
        m.name = a.strings[name];
        m.flags = r.u8();
        if (m.flags & 8) {
            auto k = r.count();
            if (k > m.params.size())
                fail("Invalid optional parameters");
            m.optional.reserve(k);
            while (k--) {
                Method::Optional optional;
                optional.value = r.var();
                optional.kind = r.u8();
                if (optional.kind == 1 && optional.value >= a.strings.size())
                    fail("Invalid optional string default");
                if (optional.kind == 3 && optional.value >= a.ints.size())
                    fail("Invalid optional integer default");
                if (optional.kind == 4 && optional.value >= a.uints.size())
                    fail("Invalid optional unsigned default");
                if (optional.kind == 5 && optional.value >= a.doubles.size())
                    fail("Invalid optional double default");
                m.optional.push_back(optional);
            }
        }
        if (m.flags & 128) {
            m.parameterNames.reserve(m.params.size());
            for (size_t j = 0; j < m.params.size(); ++j) {
                auto name = r.var();
                if (name >= a.strings.size())
                    fail("Invalid parameter name");
                m.parameterNames.push_back(name);
            }
        }
        a.methods.push_back(std::move(m));
    }
    for (uint32_t i = 0, n = r.count(); i < n; ++i) {
        r.var();
        auto k = r.count();
        for (uint32_t j = 0; j < k; ++j)
            r.var();
        for (uint32_t j = 0; j < k; ++j)
            r.var();
    }
    a.classes = r.count();
    a.classInfo.resize(a.classes);
    for (uint32_t i = 0; i < a.classes; ++i) {
        auto className = r.var();
        auto baseName = r.var();
        auto flags = r.u8();
        if (flags & 8)
            r.var();
        auto n = r.count();
        while (n--) {
            const auto interfaceName = r.var();
            if (interfaceName >= a.names.size())
                fail("Invalid interface name");
            a.classInfo[i].interfaces.push_back(a.names.at(interfaceName));
        }
        auto instanceInitializer = r.var();
        if (instanceInitializer >= a.methods.size())
            fail("Invalid instance initializer");
        if (className >= a.names.size())
            fail("Invalid class name");
        a.classNames.push_back(a.names.at(className));
        a.classInfo[i].name = a.names.at(className);
        a.classInfo[i].base = baseName < a.names.size() ? a.names.at(baseName) : QString();
        a.classInfo[i].instanceInitializer = instanceInitializer;
        traits(r, a.hasTraits, &a.names, nullptr, &a.classInfo[i].instanceTraits);
    }
    for (uint32_t i = 0; i < a.classes; ++i) {
        auto classInitializer = r.var();
        if (classInitializer >= a.methods.size())
            fail("Invalid class initializer");
        a.classInfo[i].classInitializer = classInitializer;
        traits(r, a.hasTraits, &a.names, nullptr, &a.classInfo[i].classTraits);
    }
    for (uint32_t i = 0, n = r.count(); i < n; ++i) {
        auto init = r.var();
        if (init >= a.methods.size())
            fail("Invalid script initializer");
        a.scripts.push_back(init);
        traits(r, a.hasTraits, &a.names, &a.scriptTraits);
    }
    std::vector<bool> seen(a.methods.size());
    for (uint32_t i = 0, n = r.count(); i < n; ++i) {
        Body b;
        b.method = r.var();
        if (b.method >= a.methods.size() || seen[b.method])
            fail("Invalid or duplicate method body");
        seen[b.method] = true;
        b.maxStack = r.var();
        b.locals = r.var();
        b.scope = r.var();
        b.maxScope = r.var();
        if (b.maxStack > 65536 || b.locals > 65536 || b.scope > b.maxScope)
            fail("Invalid method limits");
        b.code = r.take(r.var());
        b.exceptions = r.count();
        for (uint32_t j = 0; j < b.exceptions; ++j) {
            auto from = r.var(), to = r.var(), target = r.var();
            auto type = r.var(), name = r.var();
            if (from >= to || to > uint32_t(b.code.size()) || target >= uint32_t(b.code.size()))
                fail("Invalid exception range");
            b.handlers.push_back({from, to, target, type, name});
        }
        traits(r, a.hasTraits, &a.names, nullptr, &b.activationTraits);
        a.bodies.push_back(std::move(b));
    }
    if (r.remaining())
        fail("Trailing ABC bytes");
    return a;
}
} // namespace nsr
