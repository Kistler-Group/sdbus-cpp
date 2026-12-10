/**
 * (C) 2016 - 2021 KISTLER INSTRUMENTE AG, Winterthur, Switzerland
 * (C) 2016 - 2026 Stanislav Angelovic <stanislav.angelovic@protonmail.com>
 *
 * @file ProxyGenerator.cpp
 *
 * Created on: Feb 1, 2017
 * Project: sdbus-c++
 * Description: High-level D-Bus IPC C++ library based on sd-bus
 *
 * This file is part of sdbus-c++.
 *
 * sdbus-c++ is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation, either version 2.1 of the License, or
 * (at your option) any later version.
 *
 * sdbus-c++ is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with sdbus-c++. If not, see <http://www.gnu.org/licenses/>.
 */

// Own
#include "generator_utils.h"
#include "ProxyGenerator.h"

// STL
#include <iostream>
#include <cstdlib>
#include <algorithm>
#include <iterator>
#include <optional>
#include <regex>

using std::endl;

using sdbuscpp::xml::Document;
using sdbuscpp::xml::Node;
using sdbuscpp::xml::Nodes;

// Possible implementation backends of async methods
enum class AsyncImpl { Callback, Future, Awaitable, DirectCallback };

/**
 * Generate proxy code - client glue
 */
int ProxyGenerator::transformXmlToFileImpl(const Document &doc, const char *filename) const
{
    Node &root = *(doc.root);
    Nodes interfaces = root["interface"];

    std::ostringstream code;
    code << createHeader(filename, StubType::PROXY);

    for (const auto& interface : interfaces)
    {
        code << processInterface(*interface);
    }

    code << "#endif" << endl;

    return writeToFile(filename, code.str());
}


std::string ProxyGenerator::processInterface(Node& interface) const
{
    std::string ifaceName = interface.get("name");
    std::cout << "Generating proxy code for interface " << ifaceName << endl;

    unsigned int namespacesCount = 0;
    std::string namespacesStr;
    std::tie(namespacesCount, namespacesStr) = generateNamespaces(ifaceName);

    std::ostringstream body;
    body << namespacesStr;

    std::string className = ifaceName.substr(ifaceName.find_last_of(".") + 1)
            + "_proxy";

    body << "class " << className << endl
            << "{" << endl
            << "public:" << endl
            << tab << "static constexpr const char* INTERFACE_NAME = \"" << ifaceName << "\";" << endl << endl
            << "protected:" << endl
            << tab << className << "(sdbus::IProxy& proxy)" << endl
            << tab << tab << ": m_proxy(proxy)" << endl
            << tab << "{" << endl
            << tab << "}" << endl << endl;

    // Rule of Five
    body << tab << className << "(const " << className << "&) = delete;" << endl;
    body << tab << className << "& operator=(const " << className << "&) = delete;" << endl;
    body << tab << className << "(" << className << "&&) = delete;" << endl;
    body << tab << className << "& operator=(" << className << "&&) = delete;" << endl << endl;

    body << tab << "~" << className << "() = default;" << endl << endl;

    Nodes methods = interface["method"];
    Nodes signals = interface["signal"];
    Nodes properties = interface["property"];

    std::string registration, declaration;
    std::tie(registration, declaration) = processSignals(signals);

    std::string interfaceUpdateBehavior;
    Nodes interfaceAnnotations = interface["annotation"];
    for (const auto& annotation : interfaceAnnotations)
    {
        if (annotation->get("name") == "org.freedesktop.DBus.Property.EmitsChangedSignal")
            interfaceUpdateBehavior = annotation->get("value");
    }

    std::string propertyChangeRegistration, propertyChangeDeclaration;
    std::tie(propertyChangeRegistration, propertyChangeDeclaration) = processPropertyChanges(properties, interfaceUpdateBehavior);
    registration += propertyChangeRegistration;
    declaration += propertyChangeDeclaration;

    body << tab << "void registerProxy()" << endl
         << tab << "{" << endl
         << registration
         << tab << "}" << endl << endl;

    if (!declaration.empty())
        body << declaration << endl;

    std::string methodDefinitions, asyncDeclarationsMethods;
    std::tie(methodDefinitions, asyncDeclarationsMethods) = processMethods(methods);
    std::string propertyDefinitions, asyncDeclarationsProperties;
    std::tie(propertyDefinitions, asyncDeclarationsProperties) = processProperties(properties);

    if (!asyncDeclarationsMethods.empty())
    {
        body << asyncDeclarationsMethods << endl;
    }
    if (!asyncDeclarationsProperties.empty())
    {
        body << asyncDeclarationsProperties << endl;
    }

    if (!methodDefinitions.empty())
    {
        body << "public:" << endl << methodDefinitions;
    }

    if (!propertyDefinitions.empty())
    {
        body << "public:" << endl << propertyDefinitions;
    }

    body << "private:" << endl
            << tab << "sdbus::IProxy& m_proxy;" << endl
            << "};" << endl << endl
            << std::string(namespacesCount, '}') << " // namespaces" << endl << endl;

    return body.str();
}

std::tuple<std::string, std::string> ProxyGenerator::processMethods(const Nodes& methods) const
{
    const std::regex patternTimeout{R"(^(\d+)(min|s|ms|us)?$)"};

    std::ostringstream definitionSS, asyncDeclarationSS;

    for (const auto& method : methods)
    {
        auto name = method->get("name");
        auto nameSafe = mangle_name(name);
        Nodes args = (*method)["arg"];
        Nodes inArgs = args.select("direction" , "in");
        Nodes outArgs = args.select("direction" , "out");

        bool dontExpectReply{false};
        std::optional<AsyncImpl> asyncImpl;
        std::string timeoutValue;
        std::smatch smTimeout;

        Nodes annotations = (*method)["annotation"];
        for (const auto& annotation : annotations)
        {
            const auto annotationName = annotation->get("name");
            const auto annotationValue = annotation->get("value");

            if (annotationName == "org.freedesktop.DBus.Method.NoReply" && annotationValue == "true")
                dontExpectReply = true;
            else
            {
                if (annotationName == "org.freedesktop.DBus.Method.Async"
                     && (annotationValue == "client" || annotationValue == "clientserver" || annotationValue == "client-server"))
                {
                    if (not asyncImpl.has_value())
                    {
                        asyncImpl = AsyncImpl::Callback; // Default to callback
                    }
                }
                else if (annotationName == "org.freedesktop.DBus.Method.Async.ClientImpl" && annotationValue == "callback")
                    asyncImpl = AsyncImpl::Callback;
                else if (annotationName == "org.freedesktop.DBus.Method.Async.ClientImpl" && annotationValue == "direct-callback")
                    asyncImpl = AsyncImpl::DirectCallback;
                else if (annotationName == "org.freedesktop.DBus.Method.Async.ClientImpl" && (annotationValue == "future" || annotationValue == "std::future"))
                    asyncImpl = AsyncImpl::Future;
                else if (annotationName == "org.freedesktop.DBus.Method.Async.ClientImpl" && (annotationValue == "awaitable" || annotationValue == "coroutine"))
                    asyncImpl = AsyncImpl::Awaitable;
            }
            if (annotationName == "org.freedesktop.DBus.Method.Timeout")
                timeoutValue = annotationValue;
        }
        if (dontExpectReply && outArgs.size() > 0)
        {
            std::cerr << "Function: " << name << ": ";
            std::cerr << "Option 'org.freedesktop.DBus.Method.NoReply' not allowed for methods with 'out' variables! Option ignored..." << std::endl;
            dontExpectReply = false;
        }
        if (!timeoutValue.empty() && dontExpectReply)
        {
            std::cerr << "Function: " << name << ": ";
            std::cerr << "Option 'org.freedesktop.DBus.Method.Timeout' not allowed for 'NoReply' methods! Option ignored..." << std::endl;
            timeoutValue.clear();
        }

        if (!timeoutValue.empty() && !std::regex_match(timeoutValue, smTimeout, patternTimeout))
        {
            std::cerr << "Function: " << name << ": ";
            std::cerr << "Option 'org.freedesktop.DBus.Method.Timeout' has unsupported timeout value! Option ignored..." << std::endl;
            timeoutValue.clear();
        }

        auto retType = outArgsToType(outArgs);
        auto retTypeBare = outArgsToType(outArgs, true);
        std::string inArgStr, inArgTypeStr;
        std::tie(inArgStr, inArgTypeStr, std::ignore, std::ignore) = argsToNamesAndTypes(inArgs);
        std::string outArgStr, outArgTypeStr;
        std::tie(outArgStr, outArgTypeStr, std::ignore, std::ignore) = argsToNamesAndTypes(outArgs);

        // Determine return type based on async implementation
        std::string realRetType;
        if (asyncImpl.has_value() && !dontExpectReply)
        {
            if (*asyncImpl == AsyncImpl::Future)
                realRetType = "std::future<" + retType + ">";
            else if (*asyncImpl == AsyncImpl::Awaitable)
                realRetType = "sdbus::Awaitable<" + retType + ">";
            else // Callback
                realRetType = "sdbus::PendingAsyncCall";
        }
        else if (asyncImpl.has_value())
        {
            realRetType = "void";
        }
        else
        {
            realRetType = retType;
        }

        if (asyncImpl.has_value() && *asyncImpl == AsyncImpl::DirectCallback)
        {
            definitionSS << tab << "template <typename F>" << endl
                << tab << realRetType << " " << nameSafe << "(" << inArgTypeStr << (not inArgTypeStr.empty() ? ", " : "") << "F&& callback" << ")" << endl
                << tab << "{" << endl;
        }
        else
        {
            definitionSS << tab << realRetType << " " << nameSafe << "(" << inArgTypeStr << ")" << endl
                    << tab << "{" << endl;
        }

        if (!timeoutValue.empty())
        {
            definitionSS << tab << tab << "using namespace std::chrono_literals;" << endl;
        }

        if (outArgs.size() > 0 && !asyncImpl.has_value())
        {
            definitionSS << tab << tab << retType << " result;" << endl;
        }

        definitionSS << tab << tab << (asyncImpl.has_value() && !dontExpectReply ? "return " : "")
                     << "m_proxy.callMethod" << (asyncImpl.has_value() ? "Async" : "") << "(\"" << name << "\").onInterface(INTERFACE_NAME)";

        if (!timeoutValue.empty())
        {
            const auto val = smTimeout.str(1);
            const auto unit = smTimeout.str(2);
            definitionSS << ".withTimeout(" << val << (unit.empty() ? "us" : unit) << ")";
        }

        if (inArgs.size() > 0)
        {
            definitionSS << ".withArguments(" << inArgStr << ")";
        }

        if (asyncImpl.has_value() && !dontExpectReply)
        {
            auto nameBigFirst = name;
            nameBigFirst[0] = islower(nameBigFirst[0]) ? nameBigFirst[0] + 'A' - 'a' : nameBigFirst[0];

            if (*asyncImpl == AsyncImpl::Future)
            {
                definitionSS << ".getResultAsFuture<" << retTypeBare << ">()";
            }
            else if (*asyncImpl == AsyncImpl::Awaitable)
            {
                definitionSS << ".getResultAsAwaitable<" << retTypeBare << ">()";
            }
            else if (*asyncImpl == AsyncImpl::DirectCallback)
            {
                definitionSS << ".uponReplyInvoke(std::forward<F>(callback))";
            }
            else // Callback
            {
                definitionSS << ".uponReplyInvoke([this](std::optional<sdbus::Error> error" << (outArgTypeStr.empty() ? "" : ", ") << outArgTypeStr << ")"
                                                 "{ this->on" << nameBigFirst << "Reply(" << outArgStr << (outArgStr.empty() ? "" : ", ") << "std::move(error)); })";

                asyncDeclarationSS << tab << "virtual void on" << nameBigFirst << "Reply("
                                   << outArgTypeStr << (outArgTypeStr.empty() ? "" : ", ")  << "std::optional<sdbus::Error> error) = 0;" << endl;
            }
        }
        else if (outArgs.size() > 0)
        {
            definitionSS << ".storeResultsTo(result);" << endl
                         << tab << tab << "return result";
        }
        else if (dontExpectReply)
        {
            definitionSS << ".dontExpectReply()";
        }

        definitionSS << ";" << endl << tab << "}" << endl << endl;
    }

    return std::make_tuple(definitionSS.str(), asyncDeclarationSS.str());
}

std::tuple<std::string, std::string> ProxyGenerator::processSignals(const Nodes& signals) const
{
    std::ostringstream registrationSS, declarationSS;

    for (const auto& signal : signals)
    {
        auto name = signal->get("name");
        Nodes args = (*signal)["arg"];

        auto nameBigFirst = name;
        nameBigFirst[0] = islower(nameBigFirst[0]) ? nameBigFirst[0] + 'A' - 'a' : nameBigFirst[0];

        std::string argStr, argTypeStr, argTypeStrWithAttribute;
        std::tie(argStr, argTypeStr, std::ignore, std::ignore) = argsToNamesAndTypes(args);
        std::tie(std::ignore, argTypeStrWithAttribute, std::ignore, std::ignore) = argsToNamesAndTypes(args, false, true);

        registrationSS << tab << tab << "m_proxy"
                ".uponSignal(\"" << name << "\")"
                ".onInterface(INTERFACE_NAME)"
                ".call([this](" << argTypeStr << ")"
                "{ this->on" << nameBigFirst << "(" << argStr << "); });" << endl;

        declarationSS << tab << "virtual void on" << nameBigFirst << "(" << argTypeStrWithAttribute << ") {}" << endl;
    }

    return std::make_tuple(registrationSS.str(), declarationSS.str());
}

std::tuple<std::string, std::string> ProxyGenerator::processProperties(const Nodes& properties) const
{
    std::ostringstream propertySS, asyncDeclarationSS;
    for (const auto& property : properties)
    {
        auto propertyName = property->get("name");
        auto propertyNameSafe = mangle_name(propertyName);
        auto propertyAccess = property->get("access");
        auto propertySignature = property->get("type");

        auto propertyType = signature_to_type(propertySignature);
        auto propertyArg = std::string("value");
        auto propertyTypeArg = std::string("const ") + propertyType + "& " + propertyArg;

        std::optional<AsyncImpl> asyncImplGet;
        std::optional<AsyncImpl> asyncImplSet;

        Nodes annotations = (*property)["annotation"];
        for (const auto& annotation : annotations)
        {
            const auto annotationName = annotation->get("name");
            const auto annotationValue = annotation->get("value");

            if (annotationName == "org.freedesktop.DBus.Property.Get.Async" && annotationValue == "client") // Server-side not supported (may be in the future)
            {
                if (not asyncImplGet.has_value())
                {
                    asyncImplGet = AsyncImpl::Callback; // Default to callback
                }
            }
            else if (annotationName == "org.freedesktop.DBus.Property.Get.Async.ClientImpl" && annotationValue == "callback")
                asyncImplGet = AsyncImpl::Callback;
            else if (annotationName == "org.freedesktop.DBus.Property.Get.Async.ClientImpl" && annotationValue == "direct-callback")
                asyncImplGet = AsyncImpl::DirectCallback;
            else if (annotationName == "org.freedesktop.DBus.Property.Get.Async.ClientImpl" && (annotationValue == "future" || annotationValue == "std::future"))
                asyncImplGet = AsyncImpl::Future;
            else if (annotationName == "org.freedesktop.DBus.Property.Get.Async.ClientImpl" && (annotationValue == "awaitable" || annotationValue == "coroutine"))
                asyncImplGet = AsyncImpl::Awaitable;
            else if (annotationName == "org.freedesktop.DBus.Property.Set.Async" && annotationValue == "client") // Server-side not supported (may be in the future)
            {
                if (not asyncImplSet.has_value())
                {
                    asyncImplSet = AsyncImpl::Callback; // Default to callback
                }
            }
            else if (annotationName == "org.freedesktop.DBus.Property.Set.Async.ClientImpl" && annotationValue == "callback")
                asyncImplSet = AsyncImpl::Callback;
            else if (annotationName == "org.freedesktop.DBus.Property.Set.Async.ClientImpl" && annotationValue == "direct-callback")
                asyncImplSet = AsyncImpl::DirectCallback;
            else if (annotationName == "org.freedesktop.DBus.Property.Set.Async.ClientImpl" && (annotationValue == "future" || annotationValue == "std::future"))
                asyncImplSet = AsyncImpl::Future;
            else if (annotationName == "org.freedesktop.DBus.Property.Set.Async.ClientImpl" && (annotationValue == "awaitable" || annotationValue == "coroutine"))
                asyncImplSet = AsyncImpl::Awaitable;
        }

        if (propertyAccess == "read" || propertyAccess == "readwrite")
        {
            // Determine return type based on async implementation
            std::string realRetType;
            if (asyncImplGet.has_value())
            {
                if (*asyncImplGet == AsyncImpl::Future)
                    realRetType = "std::future<sdbus::Variant>";
                else if (*asyncImplGet == AsyncImpl::Awaitable)
                    realRetType = "sdbus::Awaitable<sdbus::Variant>";
                else // Callback
                    realRetType = "sdbus::PendingAsyncCall";
            }
            else
            {
                realRetType = propertyType;
            }

            if (asyncImplGet.has_value() && asyncImplGet.value() == AsyncImpl::DirectCallback)
            {
                propertySS << tab << "template <typename F>" << endl
                    << tab << realRetType << " " << propertyNameSafe << "(F&& callback)" << endl;
            }
            else
            {
                propertySS << tab << realRetType << " " << propertyNameSafe << "()" << endl;
            }

            propertySS << tab << "{" << endl;
            propertySS << tab << tab << "return m_proxy.getProperty" << (asyncImplGet.has_value() ? "Async" : "") << "(\"" << propertyName << "\")"
                            ".onInterface(INTERFACE_NAME)";

            if (!asyncImplGet.has_value())
            {
                propertySS << ".get<" << realRetType << ">()";
            }
            else
            {
                auto nameBigFirst = propertyName;
                nameBigFirst[0] = islower(nameBigFirst[0]) ? nameBigFirst[0] + 'A' - 'a' : nameBigFirst[0];

                if (*asyncImplGet == AsyncImpl::Future)
                {
                    propertySS << ".getResultAsFuture()";
                }
                else if (*asyncImplGet == AsyncImpl::Awaitable)
                {
                    propertySS << ".getResultAsAwaitable()";
                }
                else if (*asyncImplGet == AsyncImpl::DirectCallback)
                {
                    propertySS << ".uponReplyInvoke(std::forward<F>(callback))";
                }
                else // Callback
                {
                    propertySS << ".uponReplyInvoke([this](std::optional<sdbus::Error> error, const sdbus::Variant& value)"
                                                   "{ this->on" << nameBigFirst << "PropertyGetReply(value.get<" << propertyType << ">(), std::move(error)); })";

                    asyncDeclarationSS << tab << "virtual void on" << nameBigFirst << "PropertyGetReply("
                                       << "const " << propertyType << "& value, std::optional<sdbus::Error> error) = 0;" << endl;
                }
            }
            propertySS << ";" << endl << tab << "}" << endl << endl;
        }

        if (propertyAccess == "readwrite" || propertyAccess == "write")
        {
            if (propertySignature == "v")
                propertyArg = "{" + propertyArg + ", sdbus::embed_variant}";

            // Determine return type based on async implementation
            std::string realRetType;
            if (asyncImplSet.has_value())
            {
                if (*asyncImplSet == AsyncImpl::Future)
                    realRetType = "std::future<void>";
                else if (*asyncImplSet == AsyncImpl::Awaitable)
                    realRetType = "sdbus::Awaitable<void>";
                else // Callback
                    realRetType = "sdbus::PendingAsyncCall";
            }
            else
            {
                realRetType = "void";
            }

            if (asyncImplSet.has_value() && asyncImplSet.value() == AsyncImpl::DirectCallback)
            {
                propertySS << tab << "template <typename F>" << endl
                    << tab << realRetType << " " << propertyNameSafe << "(" << propertyTypeArg << (not propertyTypeArg.empty() ? ", " : "") << "F&& callback)" << endl;
            }
            else
            {
                propertySS << tab << realRetType << " " << propertyNameSafe << "(" << propertyTypeArg << ")" << endl;
            }

            propertySS << tab << "{" << endl;
            propertySS << tab << tab << (asyncImplSet.has_value() ? "return " : "") << "m_proxy.setProperty" << (asyncImplSet.has_value() ? "Async" : "")
                       << "(\"" << propertyName << "\")"
                            ".onInterface(INTERFACE_NAME)"
                            ".toValue(" << propertyArg << ")";

            if (asyncImplSet.has_value())
            {
                auto nameBigFirst = propertyName;
                nameBigFirst[0] = islower(nameBigFirst[0]) ? nameBigFirst[0] + 'A' - 'a' : nameBigFirst[0];

                if (*asyncImplSet == AsyncImpl::Future)
                {
                    propertySS << ".getResultAsFuture()";
                }
                else if (*asyncImplSet == AsyncImpl::Awaitable)
                {
                    propertySS << ".getResultAsAwaitable()";
                }
                else if (*asyncImplSet == AsyncImpl::DirectCallback)
                {
                    propertySS << ".uponReplyInvoke(std::forward<T>(callback))";
                }
                else // Callback
                {
                    propertySS << ".uponReplyInvoke([this](std::optional<sdbus::Error> error)"
                                  "{ this->on" << nameBigFirst << "PropertySetReply(std::move(error)); })";

                    asyncDeclarationSS << tab << "virtual void on" << nameBigFirst << "PropertySetReply("
                                       << "std::optional<sdbus::Error> error) = 0;" << endl;
                }
            }

            propertySS << ";" << endl << tab << "}" << endl << endl;
        }
    }

    return std::make_tuple(propertySS.str(), asyncDeclarationSS.str());
}

std::tuple<std::string, std::string> ProxyGenerator::processPropertyChanges( const Nodes& properties
                                                                           , const std::string& interfaceUpdateBehavior ) const
{
    std::ostringstream changedSS, invalidatedSS, declarationSS;

    for (const auto& property : properties)
    {
        auto propertyName = property->get("name");
        auto propertyAccess = property->get("access");
        auto propertySignature = property->get("type");

        // Per D-Bus specification, the property-level annotation overrides the interface-level one,
        // and the default (no annotation) is `true`
        auto updateBehavior = interfaceUpdateBehavior.empty() ? std::string("true") : interfaceUpdateBehavior;
        Nodes annotations = (*property)["annotation"];
        for (const auto& annotation : annotations)
        {
            if (annotation->get("name") == "org.freedesktop.DBus.Property.EmitsChangedSignal")
                updateBehavior = annotation->get("value");
        }

        // Write-only properties cannot be read, `const` and `false` properties never emit PropertiesChanged
        if (propertyAccess == "write" || (updateBehavior != "true" && updateBehavior != "invalidates"))
            continue;

        auto propertyType = signature_to_type(propertySignature);
        auto nameBigFirst = mangle_name(propertyName);
        nameBigFirst[0] = islower(nameBigFirst[0]) ? nameBigFirst[0] + 'A' - 'a' : nameBigFirst[0];
        auto handlerName = "on" + nameBigFirst + "PropertyChanged";
        auto elsePrefix = changedSS.tellp() == 0 ? "" : "else ";

        // Changed and invalidated lists are both checked regardless of the annotation, so that a server
        // which does not exactly follow the annotation still has its changes delivered
        changedSS << tab << tab << tab << tab << elsePrefix << "if (name == \"" << propertyName << "\")" << endl
                  << tab << tab << tab << tab << tab << "this->" << handlerName << "(value.get<" << propertyType << ">());" << endl;
        invalidatedSS << tab << tab << tab << tab << elsePrefix << "if (name == \"" << propertyName << "\")" << endl
                      << tab << tab << tab << tab << tab << "this->" << handlerName << "(std::nullopt);" << endl;

        declarationSS << tab << "virtual void " << handlerName << "(const std::optional<" << propertyType << ">& /*value*/) {}" << endl;
    }

    if (changedSS.tellp() == 0)
        return std::make_tuple(std::string{}, std::string{});

    std::ostringstream registrationSS;
    registrationSS << tab << tab << "m_proxy"
                      ".uponSignal(\"PropertiesChanged\")"
                      ".onInterface(\"org.freedesktop.DBus.Properties\")"
                      ".call([this]( const sdbus::InterfaceName& interfaceName"
                      ", const std::map<sdbus::PropertyName, sdbus::Variant>& changedProperties"
                      ", const std::vector<sdbus::PropertyName>& invalidatedProperties )" << endl
                   << tab << tab << "{" << endl
                   << tab << tab << tab << "if (interfaceName != INTERFACE_NAME)" << endl
                   << tab << tab << tab << tab << "return;" << endl
                   << tab << tab << tab << "for (const auto& [name, value] : changedProperties)" << endl
                   << tab << tab << tab << "{" << endl
                   << changedSS.str()
                   << tab << tab << tab << "}" << endl
                   << tab << tab << tab << "for (const auto& name : invalidatedProperties)" << endl
                   << tab << tab << tab << "{" << endl
                   << invalidatedSS.str()
                   << tab << tab << tab << "}" << endl
                   << tab << tab << "});" << endl;

    return std::make_tuple(registrationSS.str(), declarationSS.str());
}
