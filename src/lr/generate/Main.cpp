#include "lr/generate/Project.h"
#include <iostream>
#include <mimalloc-new-delete.h>

namespace lr::native::generate {

void Project::run() const {
    if (mCommand == "build" || mCommand == "bundle" || mCommand == "pack") return generate();
    if (mInput.empty()) throw std::runtime_error("--input is required");
    if (mCommand == "stats" || mCommand == "summary" || mCommand == "dump") return report();
    if (mCommand == "extract") {
        if (mSection.empty() || mOutput.empty()) throw std::runtime_error("extract requires --section and --output");
        auto archive = checked(native_data::Archive::open(mInput));
        return checked(archive.extract(mSection, mOutput));
    }

    Context context({mInput});
    auto&   package = context.mPackages.back();
    if (mCommand == "inspect") return package.inspect();
    if (mOutput.empty()) throw std::runtime_error("--output is required");
    if (mCommand == "prepare" || mCommand == "emit") {
        if (package.mManifest.mCompiler != Compilation::compilerVersion())
            throw std::runtime_error("SDK compiler mismatch");
        if (mCommand == "prepare") {
            context.writeImport(mOutput);
            std::cout << pathText(mOutput / "import.rsp") << '\n';
        } else {
            context.emit(mOutput);
            std::cout << pathText(mOutput) << '\n';
        }
    } else if (mCommand == "restore") {
        context.restore(mOutput);
        std::cout << pathText(mOutput / "source.rsp") << '\n';
    } else if (mCommand == "export") context.exportSources(mOutput);
}

} // namespace lr::native::generate

#if defined(_WIN32)
int wmain(int count, wchar_t** arguments) try {
    std::vector<std::string> storage;
    std::vector<char*>       utf8;
    storage.reserve(count);
    for (int index = 0; index < count; ++index) {
        auto value = std::filesystem::path(arguments[index]).u8string();
        storage.emplace_back(reinterpret_cast<char const*>(value.data()), value.size());
        utf8.push_back(storage.back().data());
    }
    lr::native::generate::Project(count, utf8.data()).run();
#else
int main(int count, char** arguments) try {
    lr::native::generate::Project(count, arguments).run();
#endif
    return 0;
} catch (std::exception const& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
