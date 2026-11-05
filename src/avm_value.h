#pragma once

#include <QString>
#include <functional>
#include <memory>
#include <variant>
#include <vector>

namespace nsr {

class AvmObject;
class AvmClass;
class AvmCallable;
using AvmObjectPtr = std::shared_ptr<AvmObject>;
using AvmClassPtr = std::shared_ptr<AvmClass>;
using AvmCallablePtr = std::shared_ptr<AvmCallable>;
using AvmFunction = std::function<double(const std::vector<double> &)>;
using AvmEventFunction = std::function<double(const AvmObjectPtr &)>;
using AvmConstructor = std::function<AvmObjectPtr()>;
using AvmValue = std::variant<std::monostate, std::nullptr_t, double, bool, QString, AvmObjectPtr,
                              AvmFunction, AvmEventFunction, AvmCallablePtr, AvmConstructor>;

} // namespace nsr
