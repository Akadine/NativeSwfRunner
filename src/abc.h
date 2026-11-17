#pragma once
#include "avm_value.h"
#include "reader.h"
#include <QHash>
#include <QStringList>
#include <memory>
#include <vector>
namespace nsr {
struct Method {
    struct Optional {
        uint32_t value = 0;
        uint8_t kind = 0;
    };
    uint32_t result = 0;
    std::vector<uint32_t> params;
    std::vector<Optional> optional;
    std::vector<uint32_t> parameterNames;
    QString name;
    uint8_t flags = 0;
};
struct Trait {
    QString name;
    uint8_t kind = 0;
    uint32_t slot = 0;
    uint32_t type = 0;
    uint32_t value = 0;
    uint8_t valueKind = 0;
};
struct Body {
    struct Exception {
        uint32_t from = 0;
        uint32_t to = 0;
        uint32_t target = 0;
        uint32_t type = 0;
        uint32_t name = 0;
    };
    uint32_t method = 0, maxStack = 0, locals = 0, scope = 0, maxScope = 0, exceptions = 0;
    QByteArray code;
    std::vector<Exception> handlers;
    std::vector<Trait> activationTraits;
};
struct ClassInfo {
    QString name;
    QString base;
    std::vector<QString> interfaces;
    uint32_t instanceInitializer = 0;
    uint32_t classInitializer = 0;
    std::vector<Trait> instanceTraits;
    std::vector<Trait> classTraits;
};
struct Abc {
    QString name;
    uint16_t minor = 0, major = 0;
    uint32_t classes = 0;
    std::vector<int32_t> ints{0};
    std::vector<uint32_t> uints{0};
    std::vector<double> doubles{0};
    std::vector<QString> strings{QString()}, names{QString()};
    std::vector<QString> classNames, scriptTraits;
    std::vector<ClassInfo> classInfo;
    std::vector<Method> methods;
    std::vector<Body> bodies;
    std::vector<uint32_t> scripts;
    bool hasTraits = false;
    static Abc parse(const QByteArray &bytes, const QString &name);
};
struct CompileResult {
    int compiled = 0, interpreted = 0, rejected = 0;
    QStringList diagnostics;
    // Aggregated rejection categories make large SWFs actionable without
    // dumping thousands of duplicate method diagnostics.
    QHash<QString, int> rejectionGroups;
    QStringList coverageReport() const;
};
class NativeCompiler {
  public:
    NativeCompiler();
    ~NativeCompiler();
    NativeCompiler(const NativeCompiler &) = delete;
    CompileResult compile(const std::vector<Abc> &files);
    double invoke(size_t abc, uint32_t method, const std::vector<double> &args = {}) const;
    AvmValue invokeValue(size_t abc, uint32_t method,
                         const std::vector<AvmValue> &args = {}) const;
    bool contains(size_t abc, uint32_t method) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace nsr
