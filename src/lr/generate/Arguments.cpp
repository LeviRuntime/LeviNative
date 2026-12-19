#include "lr/generate/Project.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <clang/Tooling/ArgumentsAdjusters.h>
#include <clang/Tooling/CompilationDatabase.h>
#include <clang/Tooling/JSONCompilationDatabase.h>
#include <fstream>
#include <iomanip>
#include <llvm/ADT/StringExtras.h>
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Object/Archive.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <sstream>

namespace lr::native::generate {

std::string quoteText(std::string_view value) {
    std::ostringstream stream;
    stream << std::quoted(value);
    return stream.str();
}

// clang-cl forwards these Clang driver options through /clang:.
std::vector<std::string> Compilation::driverArguments(std::vector<std::string> const& arguments) {
    std::vector<std::string> result;
    bool                     cl = std::ranges::find(arguments, "--driver-mode=cl") != arguments.end();
    for (size_t i = 0; i < arguments.size(); ++i) {
        auto& argument = arguments[i];
        if (cl && (argument == "-ivfsoverlay" || argument == "-include-pch" || argument == "-isystem")) {
            result.push_back("/clang:" + argument);
            result.push_back("/clang:" + arguments.at(++i));
        } else result.push_back(argument);
    }
    return result;
}

std::string Compilation::responseText(std::vector<std::string> const& arguments) {
    // The standalone driver otherwise searches ../lib/clang relative to clang++.exe.
    auto response = quoteText("-resource-dir=" + pathText(Toolchain::current().mResourceDir)) + '\n';
    for (auto& argument : driverArguments(arguments)) response += quoteText(argument) + '\n';
    return response;
}

Project::Project(int count, char** arguments) {
    static constexpr auto commands = std::to_array<std::string_view>(
        {"build",
         "bundle",
         "pack",
         "extract",
         "inspect",
         "summary",
         "stats",
         "dump",
         "export",
         "prepare",
         "restore",
         "emit"}
    );
    if (count < 2) throw std::runtime_error("Usage: LeviNativeGenerate " + llvm::join(commands, "|") + " [options]");
    mCommand = arguments[1];
    if (!std::ranges::contains(commands, mCommand)) throw std::runtime_error("Unknown command: " + mCommand);
    auto addLinkFile = [](auto& owner, std::string const& file) {
        auto name = pathText(pathValue(file).filename());
        if (!native_data::Manifest::validStaticLibrary(name))
            throw std::runtime_error("Invalid link archive name: " + file);
        owner.mLinks.push_back(name);
        auto buffer = llvm::MemoryBuffer::getFile(file, false, false);
        if (!buffer) throw std::runtime_error("Cannot open link archive: " + file);
        auto archive = llvm::object::Archive::create((*buffer)->getMemBufferRef());
        if (!archive) throw std::runtime_error(file + ": " + llvm::toString(archive.takeError()));
        if ((*archive)->isThin()) throw std::runtime_error("Cannot distribute thin archive: " + file);
        // COFF import libraries use the same extension and archive format as static libraries.
        bool        importLibrary{};
        llvm::Error error = llvm::Error::success();
        for (auto& child : (*archive)->children(error)) {
            auto member = child.getMemoryBufferRef();
            if (!member) throw std::runtime_error(file + ": " + llvm::toString(member.takeError()));
            importLibrary = llvm::identify_magic(member->getBuffer()) == llvm::file_magic::coff_import_library;
            if (importLibrary) break;
        }
        if (error) throw std::runtime_error(file + ": " + llvm::toString(std::move(error)));
        if (!importLibrary) owner.mStaticLibraries.push_back(std::move(name));
    };
    for (int index = 2; index < count; ++index) {
        std::string option = arguments[index];
        if (++index == count) throw std::runtime_error("Missing value for " + option);
        std::string value = arguments[index];
        if (option == "--name") mName = value;
        else if (option == "--section") mSection = value;
        else if (option == "--output") mOutput = fs::absolute(pathValue(value));
        else if (option == "--workdir") mWorkDirectory = fs::absolute(pathValue(value));
        else if (option == "--compdb") mCompilationDatabase = fs::absolute(pathValue(value));
        else if (option == "--source") mSource = fs::absolute(pathValue(value));
        else if (option == "--compile-command") {
            size_t used{};
            if (value.empty() || value.front() == '-') throw std::runtime_error("Invalid compile command index");
            mCompileCommand = std::stoull(value, &used);
            if (used != value.size()) throw std::runtime_error("Invalid compile command index");
        } else if (option == "--compression-level") {
            size_t used{};
            mCompression.mLevel = std::stoi(value, &used);
            if (used != value.size() || mCompression.mLevel < 1 || mCompression.mLevel > 22)
                throw std::runtime_error("--compression-level must be in 1..22");
        } else if (
            option == "--incremental" || option == "--omit-source-sections" || option == "--omit-ast"
            || option == "--progress" || option == "--split-system"
        ) {
            if (value != "true" && value != "false") throw std::runtime_error(option + " must be true or false");
            if (option == "--incremental") mIncremental = value == "true";
            else if (option == "--progress") mProgress = value == "true";
            else if (option == "--split-system") mSplitSystem = value == "true";
            else if (option == "--omit-source-sections") mOmitSourceSections = value == "true";
            else mOmitAstSection = value == "true";
        } else if (option == "--input") mInput = fs::absolute(pathValue(value));
        else if (option == "--root") mRoots.push_back(fs::weakly_canonical(fs::absolute(pathValue(value))));
        else if (option == "--scan") mScans.push_back(fs::weakly_canonical(fs::absolute(pathValue(value))));
        else if (option == "--package") {
            auto equal = value.find('=');
            if (equal == std::string::npos) throw std::runtime_error("--package requires Name=include-root");
            mOwners.push_back(
                {value.substr(0, equal),
                 fs::weakly_canonical(fs::absolute(pathValue(value.substr(equal + 1)))),
                 {},
                 {},
                 {}}
            );
        } else if (option == "--package-dependency") {
            auto equal = value.find('=');
            if (equal == std::string::npos) throw std::runtime_error("--package-dependency requires Name=Dependency");
            mPackageDependencies.emplace_back(value.substr(0, equal), value.substr(equal + 1));
        } else if (option == "--package-link" || option == "--package-library" || option == "--package-link-file") {
            auto equal = value.find('=');
            if (equal == std::string::npos) throw std::runtime_error("Package link requires Name=value");
            auto name = value.substr(0, equal);
            bool found{};
            for (auto& owner : mOwners) {
                if (owner.mName != name) continue;
                if (option == "--package-link-file") addLinkFile(owner, value.substr(equal + 1));
                else (option == "--package-link" ? owner.mLinks : owner.mLibraries).push_back(value.substr(equal + 1));
                found = true;
            }
            if (!found) throw std::runtime_error("Unknown package owner: " + name);
        } else if (option == "--header") mHeaders.push_back(fs::weakly_canonical(fs::absolute(pathValue(value))));
        else if (option == "--dependency") mDependencies.push_back(fs::absolute(pathValue(value)));
        else if (option == "--header-dir") mHeaderDirectories.push_back("resources/" + std::string(value) + "/");
        else if (option == "--resource" || option == "--resource-dir") addResource(value, option == "--resource-dir");
        else if (option == "--flag") mArguments.push_back(value);
        else if (option == "--link-file") addLinkFile(*this, value);
        else if (option == "--link") mLinks.push_back(value);
        else if (option == "--library") mLibraries.push_back(value);
        else if (option == "--flags") {
            std::ifstream file(pathValue(value));
            if (!file) throw std::runtime_error("Cannot read flags file");
            for (std::string line; std::getline(file, line);)
                if (!line.empty()) mArguments.push_back(line);
        } else throw std::runtime_error("Unknown argument: " + option);
    }
    loadCompilationArguments();
    if (mOmitAstSection && mCommand != "build")
        throw std::runtime_error("--omit-ast is currently supported only by build");
}

void Project::loadCompilationArguments() {
    if (mCompilationDatabase.empty()) {
        if (!mSource.empty() || mCompileCommand)
            throw std::runtime_error("--source and --compile-command require --compdb");
        return;
    }
    if (mCommand != "build" && mCommand != "bundle")
        throw std::runtime_error("--compdb is supported by build and bundle");
    auto file = mCompilationDatabase;
    if (fs::is_directory(file)) file /= "compile_commands.json";
    std::string                                          error;
    std::unique_ptr<clang::tooling::CompilationDatabase> database =
        clang::tooling::JSONCompilationDatabase::loadFromFile(
            pathText(file),
            error,
            clang::tooling::JSONCommandLineSyntax::AutoDetect
        );
    if (!database) throw std::runtime_error("Cannot load compilation database: " + error);
    auto commands = database->getAllCompileCommands();
    auto absolute = [&](std::string const& value, fs::path const& directory) {
        auto path = pathValue(value);
        return fs::weakly_canonical(path.is_absolute() ? path : directory / path);
    };
    if (!mSource.empty()) {
        auto source = fs::weakly_canonical(mSource);
        std::erase_if(commands, [&](auto& command) {
            return absolute(command.Filename, pathValue(command.Directory)) != source;
        });
    }
    if (commands.empty()) throw std::runtime_error("No matching compilation database entry");
    if (!mCompileCommand && commands.size() != 1)
        throw std::runtime_error("Ambiguous compilation database entries; select --source and/or --compile-command");
    auto index = mCompileCommand.value_or(0);
    if (index >= commands.size()) throw std::runtime_error("Compile command index is output of range");
    auto  command      = std::move(commands[index]);
    auto& line         = command.CommandLine;
    auto  compilerName = [](std::string const& executable) {
        auto name = pathValue(executable).stem().string();
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return name;
    };
    while (!line.empty()) {
        auto name = compilerName(line.front());
        if (name != "ccache" && name != "sccache" && name != "distcc" && name != "icecc") break;
        line.erase(line.begin());
        if (line.empty() || line.front().starts_with('-'))
            throw std::runtime_error("Compiler wrapper requires a direct compiler command");
    }
    if (line.empty()) throw std::runtime_error("Empty compilation database command");
    auto name = compilerName(line.front());
    bool cl   = name == "cl" || name == "clang-cl";
    // Expand after unwrapping so MSVC response files use Windows tokenization,
    // including backslashes and quoted paths with spaces.
    llvm::BumpPtrAllocator         storage;
    llvm::SmallVector<char const*> values;
    for (auto& value : line) values.push_back(value.c_str());
    llvm::cl::ExpansionContext expansion(
        storage,
        cl ? llvm::cl::TokenizeWindowsCommandLine : llvm::cl::TokenizeGNUCommandLine
    );
    expansion.setCurrentDir(command.Directory);
    if (auto error = expansion.expandResponseFiles(values))
        throw std::runtime_error("Cannot expand compilation response file: " + llvm::toString(std::move(error)));
    std::vector<std::string> expanded;
    for (auto* value : values) expanded.emplace_back(value);
    line = std::move(expanded);
    // Caller overrides follow the selected command, but must pass through the
    // same path normalization (including junctions) and action stripping.
    line.insert(line.end(), mArguments.begin() + 1, mArguments.end());
    // Clang removes the original input and language/output actions for the new
    // synthetic header, preserving the selected source's semantic options.
    command        = clang::tooling::transferCompileCommand(std::move(command), "levinative-entry.hpp");
    auto arguments = clang::tooling::getClangStripOutputAdjuster()(command.CommandLine, command.Filename);
    arguments      = clang::tooling::getClangStripDependencyFileAdjuster()(arguments, command.Filename);
    if (arguments.empty()) throw std::runtime_error("Empty compilation database command");
    std::vector<std::string> result;
    if (cl) result.push_back("--driver-mode=cl");
    auto directory = fs::absolute(pathValue(command.Directory)).lexically_normal();
    result.push_back("-working-directory=" + pathText(directory));
    for (size_t i = 1; i < arguments.size(); ++i) {
        auto& argument = arguments[i];
        // Xmake emits both '-' and '/' spellings for clang-cl. PDB output
        // options are build actions, not framework include directories (-F).
        if (cl && (argument == "-FS" || argument == "/FS")) continue;
        if (cl && (argument.starts_with("-Fd") || argument.starts_with("/Fd"))) {
            if (argument.size() == 3 && ++i >= arguments.size()) throw std::runtime_error("Missing PDB output path");
            continue;
        }
        if (argument == "--") break;
        if (argument == "-c" || argument == "/c" || argument == "-fsyntax-only") continue;
        bool rootOption = false;
        for (std::string_view option : {"--sysroot", "-isysroot", "-resource-dir"}) {
            if (argument != option && !argument.starts_with(std::string(option) + "=")) continue;
            auto value = argument == option ? std::string{} : argument.substr(option.size() + 1);
            if (argument == option) {
                if (++i >= arguments.size()) throw std::runtime_error("Missing compiler root directory");
                value = arguments[i];
            }
            if (value.empty()) throw std::runtime_error("Empty compiler root directory");
            result.push_back(std::string(option));
            result.push_back(pathText(absolute(value, directory)));
            rootOption = true;
            break;
        }
        if (rootOption) continue;
        bool artifactOption = false;
        for (std::string_view option :
             {"-include-pch", "-fmodule-file", "-fmodule-map-file", "-fprebuilt-module-path", "-fmodules-cache-path"}) {
            if (argument != option && !argument.starts_with(std::string(option) + "=")) continue;
            auto value = argument == option ? std::string{} : argument.substr(option.size() + 1);
            if (argument == option) {
                if (++i >= arguments.size()) throw std::runtime_error("Missing compiler artifact path");
                value = arguments[i];
            }
            if (value.empty()) throw std::runtime_error("Empty compiler artifact path");
            std::string module;
            if (option == "-fmodule-file") {
                auto separator = value.find('=');
                if (separator != std::string::npos) {
                    module = value.substr(0, separator + 1);
                    value.erase(0, separator + 1);
                }
            }
            auto path = module + pathText(absolute(value, directory));
            if (option == "-include-pch") result.insert(result.end(), {std::string(option), path});
            else result.push_back(std::string(option) + '=' + path);
            artifactOption = true;
            break;
        }
        if (artifactOption) continue;
        // Resolve search directories against the database context before the
        // driver interprets them (clang-cl resolves /I before -working-directory).
        bool normalized = false;
        for (std::string_view prefix :
             {"/external:I",
              "-external:I",
              "/imsvc",
              "-imsvc",
              "-isystem",
              "-iquote",
              "-idirafter",
              "-I",
              "-F",
              "/I"}) {
            if (!argument.starts_with(prefix)) continue;
            auto value = argument.substr(prefix.size());
            if (value.empty()) {
                if (++i >= arguments.size()) throw std::runtime_error("Missing include directory argument");
                value = arguments[i];
            }
            result.push_back(
                std::string(prefix) + (value.starts_with('=') ? value : pathText(absolute(value, directory)))
            );
            normalized = true;
            break;
        }
        if (!normalized) result.push_back(argument);
    }
    // Forced includes search the working directory and then header search paths.
    // Store the resolved virtual filename so restored VFS lookups avoid ./ paths.
    fs::path sysroot;
    for (size_t i = 0; i + 1 < result.size(); ++i)
        if (result[i] == "--sysroot" || result[i] == "-isysroot") sysroot = pathValue(result[i + 1]);
    struct SearchPrefix {
        std::string_view mPrefix;
        size_t           mGroup;
    };
    constexpr SearchPrefix prefixes[]{
        {"/external:I", 2},
        {"/imsvc",      2},
        {"-isystem",    2},
        {"-iquote",     0},
        {"-idirafter",  3},
        {"-I",          1},
        {"/I",          1}
    };
    std::array<std::vector<fs::path>, 4> groups;
    for (auto& argument : result) {
        for (auto& [prefix, group] : prefixes) {
            if (argument.starts_with(prefix) && argument.size() > prefix.size()) {
                auto value = argument.substr(prefix.size());
                auto path =
                    value.starts_with('=') ? sysroot / pathValue(value.substr(1)).relative_path() : pathValue(value);
                groups[group].push_back(std::move(path));
                break;
            }
        }
    }
    std::vector<fs::path> search{directory};
    // Clang groups quote/user/system/after paths independently of their command
    // line position. A directory marked system also suppresses its user entry.
    for (size_t group = 0; group < groups.size(); ++group)
        for (auto& path : groups[group]) {
            if (group == 1 && std::ranges::find(groups[2], path) != groups[2].end()) continue;
            search.push_back(path);
        }
    for (size_t i = 0; i < result.size(); ++i) {
        auto&       argument = result[i];
        std::string prefix;
        std::string value;
        if (argument == "-include" || argument == "/FI") {
            if (++i >= result.size()) throw std::runtime_error("Missing forced include argument");
            value = result[i];
        } else if (argument.starts_with("/FI")) {
            prefix = "/FI";
            value  = argument.substr(3);
        } else continue;
        for (auto& base : search) {
            auto path = absolute(value, base);
            if (!fs::is_regular_file(path)) continue;
            result[i] = prefix + pathText(path);
            break;
        }
    }
    mArguments = std::move(result);
}
} // namespace lr::native::generate
