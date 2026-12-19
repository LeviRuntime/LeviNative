#include "lr/generate/Frontend.h"
#include <algorithm>
#include <clang/AST/Attr.h>
#include <clang/AST/Decl.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/PrettyPrinter.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/Module.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <clang/Basic/Version.h>
#include <clang/Driver/CreateASTUnitFromArgs.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PreprocessingRecord.h>
#include <clang/Serialization/ASTReader.h>
#include <clang/Serialization/ModuleManager.h>
#include <clang/UnifiedSymbolResolution/USRGeneration.h>
#include <fstream>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/ADT/StringSwitch.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <map>
#include <mimalloc.h>
#include <parallel_hashmap/phmap.h>
#include <ranges>

namespace lr::native::generate {

Toolchain Toolchain::current() {
    auto generator = pathValue(llvm::sys::fs::getMainExecutable(nullptr, reinterpret_cast<void*>(&current)));
    auto directory = generator.parent_path();
    return {generator, directory / "clang++.exe", directory / "lib/clang" / CLANG_VERSION_MAJOR_STRING};
}

namespace {

class Diagnostics : public clang::DiagnosticConsumer {
public:
    static std::string format(clang::DiagnosticsEngine::Level level, clang::Diagnostic const& diagnostic) {
        std::string              result;
        llvm::raw_string_ostream output(result);
        llvm::SmallString<256>   message;
        diagnostic.FormatDiagnostic(message);
        if (diagnostic.hasSourceManager() && diagnostic.getLocation().isValid()) {
            auto location = diagnostic.getSourceManager().getPresumedLoc(diagnostic.getLocation());
            if (location.isValid())
                output << location.getFilename() << ':' << location.getLine() << ':' << location.getColumn() << ": ";
        }
        static constexpr char const* labels[]{"ignored", "note", "remark", "warning", "error", "fatal error"};
        output << labels[level] << ": " << message << '\n';
        return result;
    }

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, clang::Diagnostic const& diagnostic) override {
        clang::DiagnosticConsumer::HandleDiagnostic(level, diagnostic);
        llvm::errs() << format(level, diagnostic);
    }
};

native_data::Result<std::unique_ptr<clang::ASTUnit>> parseCpp(
    fs::path const&                 input,
    std::vector<std::string> const& arguments,
    std::optional<std::string_view> code         = {},
    bool                            reportErrors = true,
    clang::DiagnosticConsumer*      observer     = nullptr
) {
    auto tools = Toolchain::current();
    if (!fs::is_directory(tools.mResourceDir / "include"))
        return std::unexpected("Clang resource headers are missing: " + pathText(tools.mResourceDir / "include"));
    auto                     resource = pathText(tools.mResourceDir);
    std::vector<std::string> command{pathText(tools.mCompiler), "-resource-dir=" + resource};
    auto                     driverArguments = Compilation::driverArguments(arguments);
    command.insert(command.end(), driverArguments.begin(), driverArguments.end());
    command.insert(command.end(), {"-fsyntax-only", "-Xclang", "-detailed-preprocessing-record", pathText(input)});
    std::vector<char const*> raw;
    for (auto& argument : command) raw.push_back(argument.c_str());
    auto                       diagnosticOptions = std::make_shared<clang::DiagnosticOptions>();
    clang::DiagnosticConsumer* consumer          = observer ? observer
                                                 : reportErrors ? static_cast<clang::DiagnosticConsumer*>(new Diagnostics)
                                                                : new clang::IgnoringDiagConsumer;
    auto                       diagnostics =
        clang::CompilerInstance::createDiagnostics(*llvm::vfs::getRealFileSystem(), *diagnosticOptions, consumer, true);
    std::vector<clang::ASTUnit::RemappedFile> remapped;
    if (code)
        remapped.emplace_back(pathText(input), llvm::MemoryBuffer::getMemBufferCopy(*code, pathText(input)).release());
    auto unit = clang::CreateASTUnitFromCommandLine(
        raw.data(),
        raw.data() + raw.size(),
        std::make_shared<clang::PCHContainerOperations>(),
        diagnosticOptions,
        diagnostics,
        resource,
        false,
        {},
        false,
        clang::CaptureDiagsKind::None,
        remapped,
        true,
        0,
        clang::TU_Complete,
        false,
        false,
        false,
        clang::SkipFunctionBodiesScope::None,
        false,
        false,
        true // Retain the semantic state required to serialize a complete AST.
    );
    if (!unit || (reportErrors && diagnostics->hasErrorOccurred()))
        return std::unexpected("C++ translation unit contains errors");
    return unit;
}


struct HeaderProblem {
    clang::RecordDecl const*           mType;
    std::vector<clang::SourceLocation> mLocations;
};

struct HeaderDiagnosticsState {
    std::vector<HeaderProblem> mProblems;
    std::optional<size_t>      mCurrent;
    std::string                mErrors;
    std::string                mDiagnostics;
    bool                       mFailed{};
};

class HeaderDiagnostics : public clang::DiagnosticConsumer {
private:
    std::shared_ptr<HeaderDiagnosticsState> mState;

public:
    explicit HeaderDiagnostics(std::shared_ptr<HeaderDiagnosticsState> state) : mState(std::move(state)) {}

    void HandleDiagnostic(clang::DiagnosticsEngine::Level level, clang::Diagnostic const& diagnostic) override {
        clang::DiagnosticConsumer::HandleDiagnostic(level, diagnostic);
        mState->mDiagnostics += Diagnostics::format(level, diagnostic);
        if (level >= clang::DiagnosticsEngine::Error) {
            mState->mFailed = true;
            mState->mCurrent.reset();
            for (unsigned index = 0; index < diagnostic.getNumArgs(); ++index) {
                if (diagnostic.getArgKind(index) != clang::DiagnosticsEngine::ak_qualtype) continue;
                auto type   = clang::QualType::getFromOpaquePtr(reinterpret_cast<void*>(diagnostic.getRawArg(index)));
                auto record = type->getAs<clang::RecordType>();
                if (!record || record->getDecl()->getDefinition()) continue;
                mState->mCurrent = mState->mProblems.size();
                mState->mProblems.push_back({record->getDecl(), {diagnostic.getLocation()}});
                break;
            }
        } else if (level == clang::DiagnosticsEngine::Note && mState->mCurrent) {
            mState->mProblems[*mState->mCurrent].mLocations.push_back(diagnostic.getLocation());
        } else {
            mState->mCurrent.reset();
        }
        if (level == clang::DiagnosticsEngine::Note || level >= clang::DiagnosticsEngine::Error) {
            llvm::SmallString<256> message;
            diagnostic.FormatDiagnostic(message);
            if (diagnostic.hasSourceManager() && diagnostic.getLocation().isValid()) {
                auto location = diagnostic.getSourceManager().getPresumedLoc(diagnostic.getLocation());
                if (location.isValid())
                    mState->mErrors +=
                        std::string(location.getFilename()) + ':' + std::to_string(location.getLine()) + ": ";
            }
            mState->mErrors += message.str().str() + '\n';
        }
    }
};

bool retainedDeclaration(clang::Decl const* declaration) {
    // Named-module definitions keep their ownership in the restored PCM. Their
    // import declarations remain in user code rather than flattening the module.
    auto* module = declaration->getOwningModule();
    return (module && module->isNamedModule())
        || declaration->getASTContext().getSourceManager().isInSystemHeader(declaration->getLocation());
}

struct TextEdit {
public:
    unsigned    mOffset;
    unsigned    mLength;
    std::string mText;

public:
    static void apply(std::string& code, std::vector<TextEdit>& edits) {
        // Every offset was measured in the original buffer for this pass.
        std::ranges::sort(edits, std::greater{}, &TextEdit::mOffset);
        for (auto& edit : edits) code.replace(edit.mOffset, edit.mLength, edit.mText);
    }
};

class InlineVariables : public clang::RecursiveASTVisitor<InlineVariables> {
public:
    llvm::StringSet<>     mIds;
    llvm::StringSet<>     mFound;
    std::vector<unsigned> mOffsets;
    bool                  mCollect{true};
    bool                  mInvalid{};

    bool VisitVarDecl(clang::VarDecl* declaration) {
        if (retainedDeclaration(declaration)) return true;
        if (declaration->isImplicit() || declaration->isLocalVarDeclOrParm()) return true;
        if (mCollect && !declaration->isInlineSpecified()) return true;
        llvm::SmallString<128> id;
        if (clang::index::generateUSRForDecl(declaration, id)) {
            mInvalid = true;
            return false;
        }
        // Internal-linkage USRs contain a source filename. Emission changes that
        // filename, while the remaining qualified declaration identity is stable.
        auto key       = llvm::StringRef(id);
        auto separator = key.find('@');
        if (key.starts_with("c:") && separator != llvm::StringRef::npos) key = key.substr(separator);
        if (mCollect) mIds.insert(key);
        else if (mIds.contains(key)) {
            mFound.insert(key);
            if (declaration->isInlineSpecified()) return true;
            auto& sources  = declaration->getASTContext().getSourceManager();
            auto  location = declaration->getTypeSpecStartLoc();
            if (!location.isFileID() || !sources.isWrittenInMainFile(location)) {
                mInvalid = true;
                return false;
            }
            mOffsets.push_back(sources.getFileOffset(location));
        }
        return true;
    }
};

// Clang stores pragma pack as an unprintable MaxFieldAlignmentAttr. Temporary
// annotations identify even anonymous records after printing; pragmas restore
// each record's own setting, then immediately restore the surrounding state.
class PackedRecords : public clang::RecursiveASTVisitor<PackedRecords> {
private:
    struct Record {
        clang::RecordDecl*   mDeclaration;
        clang::AnnotateAttr* mMarker;
        unsigned             mAlignment;
        size_t               mFound{};
    };

    phmap::flat_hash_map<std::string_view, Record> mRecords;
    std::vector<TextEdit>                          mEdits;
    bool                                           mInvalid{};

public:
    explicit PackedRecords(clang::ASTContext& context) {
        class Gather : public clang::RecursiveASTVisitor<Gather> {
        public:
            std::map<clang::RecordDecl*, unsigned> mRecords;
            phmap::flat_hash_set<std::string_view> mAnnotations;

        public:
            bool VisitRecordDecl(clang::RecordDecl* declaration) {
                if (retainedDeclaration(declaration)) return true;
                for (auto* attribute : declaration->specific_attrs<clang::AnnotateAttr>())
                    mAnnotations.insert(attribute->getAnnotation());
                if (!declaration->isImplicit() && declaration->isThisDeclarationADefinition())
                    if (auto* attribute = declaration->getAttr<clang::MaxFieldAlignmentAttr>())
                        mRecords.emplace(declaration, attribute->getAlignment());
                return true;
            }
        } gather;
        gather.TraverseDecl(context.getTranslationUnitDecl());
        mRecords.reserve(gather.mRecords.size());
        for (auto& [declaration, alignment] : gather.mRecords) {
            auto name = "__lr_native_emit_pack_" + std::to_string(mRecords.size());
            while (gather.mAnnotations.contains(name)) name += '_';
            auto* marker = clang::AnnotateAttr::Create(context, name, nullptr, 0);
            declaration->addAttr(marker);
            mRecords.emplace(
                marker->getAnnotation(),
                Record{declaration, marker, unsigned(alignment / context.getCharWidth())}
            );
        }
    }

    ~PackedRecords() {
        for (auto& [name, record] : mRecords) llvm::erase(record.mDeclaration->getAttrs(), record.mMarker);
    }

    bool empty() const { return mRecords.empty(); }

    bool VisitRecordDecl(clang::RecordDecl* declaration) {
        if (!declaration->isThisDeclarationADefinition()) return true;
        for (auto* attribute : declaration->specific_attrs<clang::AnnotateAttr>()) {
            auto found = mRecords.find(attribute->getAnnotation());
            if (found == mRecords.end()) continue;
            auto& record  = found->second;
            auto& sources = declaration->getASTContext().getSourceManager();
            auto  begin   = declaration->getBeginLoc();
            auto  brace   = declaration->getBraceRange().getBegin();
            if (!begin.isFileID() || !brace.isFileID() || !sources.isWrittenInMainFile(begin)
                || !sources.isWrittenInMainFile(brace)) {
                mInvalid = true;
                return false;
            }
            ++record.mFound;
            mEdits.push_back(
                {sources.getFileOffset(begin), 0, "\n#pragma pack(push, " + std::to_string(record.mAlignment) + ")\n"}
            );
            mEdits.push_back({sources.getFileOffset(brace) + 1, 0, "\n#pragma pack(pop)\n"});
        }
        return true;
    }

    native_data::Result<> apply(std::string& code, clang::PrintingPolicy const& policy) {
        if (mInvalid) return std::unexpected("Cannot locate emitted packed SDK records");
        for (auto& [name, record] : mRecords) {
            std::string              marker;
            llvm::raw_string_ostream output(marker);
            record.mMarker->printPretty(output, policy);
            auto offset = code.find(marker);
            if (record.mFound != 1 || marker.empty() || offset == std::string::npos
                || code.find(marker, offset + marker.size()) != std::string::npos)
                return std::unexpected("Cannot identify emitted packed SDK record");
            mEdits.push_back({unsigned(offset), unsigned(marker.size()), {}});
        }
        TextEdit::apply(code, mEdits);
        return {};
    }
};

// DeclPrinter has no visitor for variable template specializations. Temporary
// identifiers let us locate their declarators without confusing equal spellings
// in different scopes. The AST names are restored before any semantic queries.
class TemplateVariables : public clang::RecursiveASTVisitor<TemplateVariables> {
private:
    struct Variable {
        clang::VarTemplateSpecializationDecl* mDeclaration;
        clang::DeclarationName                mName;
        std::string                           mMarker;
    };

    clang::ASTContext&    mContext;
    std::vector<Variable> mVariables;

    std::vector<clang::Token> tokens(std::string const& code) const {
        auto         location = clang::SourceLocation::getFromRawEncoding(1);
        clang::Lexer lexer(location, mContext.getLangOpts(), code.data(), code.data(), code.data() + code.size());
        std::vector<clang::Token> result;
        clang::Token              token;
        do {
            lexer.LexFromRawLexer(token);
            if (!token.isOneOf(clang::tok::eof, clang::tok::comment)) result.push_back(token);
        } while (!token.is(clang::tok::eof));
        return result;
    }

    static unsigned         offset(clang::Token const& token) { return token.getLocation().getRawEncoding() - 1; }
    static std::string_view spelling(std::string const& code, clang::Token const& token) {
        return std::string_view(code).substr(offset(token), token.getLength());
    }

public:
    explicit TemplateVariables(clang::ASTContext& context) : mContext(context) {}
    ~TemplateVariables() {
        for (auto& variable : mVariables) variable.mDeclaration->setDeclName(variable.mName);
    }

    bool VisitVarTemplateSpecializationDecl(clang::VarTemplateSpecializationDecl* declaration) {
        if (retainedDeclaration(declaration)) return true;
        // ExplicitInstantiationDecl has its own complete Clang printer.
        if (declaration->isImplicit() || declaration->getSpecializationKind() == clang::TSK_ImplicitInstantiation
            || declaration->getSpecializationKind() == clang::TSK_ExplicitInstantiationDeclaration
            || declaration->getSpecializationKind() == clang::TSK_ExplicitInstantiationDefinition)
            return true;
        auto marker = "__lr_native_emit_variable_" + std::to_string(mVariables.size());
        while (mContext.Idents.find(marker) != mContext.Idents.end()) marker += '_';
        mVariables.push_back({declaration, declaration->getDeclName(), marker});
        declaration->setDeclName(&mContext.Idents.get(marker));
        return true;
    }

    native_data::Result<> apply(std::string& code, clang::PrintingPolicy const& policy) {
        if (mVariables.empty()) return {};
        struct Pattern {
            std::vector<std::string> mPrefix;
            std::string              mHeader;
            std::string              mDeclarator;
            size_t                   mFound{};
        };
        std::vector<Pattern>                           patterns;
        phmap::flat_hash_map<std::string_view, size_t> markers;
        patterns.reserve(mVariables.size());
        markers.reserve(mVariables.size());
        for (auto& variable : mVariables) {
            auto& pattern = patterns.emplace_back();
            markers.emplace(variable.mMarker, patterns.size() - 1);
            auto*                    declaration = variable.mDeclaration;
            std::string              printed;
            llvm::raw_string_ostream output(printed);
            declaration->print(output, policy);
            for (auto& token : tokens(printed)) {
                auto text = spelling(printed, token);
                if (text == variable.mMarker) break;
                pattern.mPrefix.emplace_back(text);
            }
            llvm::raw_string_ostream header(pattern.mHeader);
            for (auto* parameters : declaration->getTemplateParameterLists())
                parameters->print(header, mContext, policy);
            if (auto* partial = llvm::dyn_cast<clang::VarTemplatePartialSpecializationDecl>(declaration))
                partial->getTemplateParameters()->print(header, mContext, policy);
            else if (declaration->getTemplateParameterLists().empty()) header << "template <> ";
            llvm::raw_string_ostream declarator(pattern.mDeclarator);
            declaration->getQualifier().print(declarator, policy);
            variable.mName.print(declarator, policy);
            auto* parameters = declaration->getSpecializedTemplate()->getTemplateParameters();
            if (auto* written = declaration->getTemplateArgsAsWritten())
                clang::printTemplateArgumentList(declarator, written->arguments(), policy, parameters);
            else
                clang::printTemplateArgumentList(
                    declarator,
                    declaration->getTemplateArgs().asArray(),
                    policy,
                    parameters
                );
        }
        auto                  values = tokens(code);
        std::vector<TextEdit> replacements;
        for (size_t index = 0; index < values.size(); ++index) {
            auto& token = values[index];
            auto  found = markers.find(spelling(code, token));
            if (found == markers.end()) continue;
            auto& pattern     = patterns[found->second];
            bool  declaration = index >= pattern.mPrefix.size();
            for (size_t part = 0; declaration && part < pattern.mPrefix.size(); ++part)
                declaration = spelling(code, values[index - pattern.mPrefix.size() + part]) == pattern.mPrefix[part];
            if (declaration) {
                ++pattern.mFound;
                replacements.push_back({offset(values[index - pattern.mPrefix.size()]), 0, pattern.mHeader});
            }
            replacements.push_back(
                {offset(token),
                 token.getLength(),
                 declaration ? pattern.mDeclarator : mVariables[found->second].mName.getAsString()}
            );
        }
        for (auto& pattern : patterns)
            if (pattern.mFound != 1) return std::unexpected("Cannot locate emitted variable template specialization");
        TextEdit::apply(code, replacements);
        return {};
    }
};

class RightQualifiers : public clang::RecursiveASTVisitor<RightQualifiers> {
private:
    struct Move {
        unsigned    mBegin;
        unsigned    mEnd;
        unsigned    mDestination;
        std::string mText;
    };

    clang::ASTContext& mContext;
    std::vector<Move>  mMoves;

public:
    explicit RightQualifiers(clang::ASTContext& context) : mContext(context) {}

    bool VisitTypeLoc(clang::TypeLoc location) {
        // Only move qualifiers around a base type specifier. A pointer, array,
        // function or reference has an inner TypeLoc and keeps its own qualifiers.
        if (location.getNextTypeLoc()) return true;
        auto& sources = mContext.getSourceManager();
        auto  begin   = location.getBeginLoc();
        auto  end     = location.getEndLoc();
        // Clang splits nested template '>>' tokens into synthetic '>' tokens.
        // Their expansion location identifies the individual character, while
        // lexing the original buffer would consume both closing angles.
        bool splitAngle = end.isMacroID() && sources.isWrittenInScratchSpace(sources.getSpellingLoc(end))
                       && *sources.getCharacterData(sources.getSpellingLoc(end)) == '>';
        if (splitAngle) end = sources.getExpansionLoc(end);
        if (!begin.isFileID() || !end.isFileID() || !sources.isWrittenInMainFile(begin)
            || !sources.isWrittenInMainFile(end))
            return true;
        auto first = begin;
        while (auto previous = clang::Lexer::findPreviousToken(first, sources, mContext.getLangOpts(), false)) {
            auto spelling = clang::Lexer::getSpelling(*previous, sources, mContext.getLangOpts());
            if (spelling != "const" && spelling != "volatile") break;
            first = previous->getLocation();
        }
        if (first == begin) return true;
        auto destination = splitAngle ? end.getLocWithOffset(1)
                                      : clang::Lexer::getLocForEndOfToken(end, 0, sources, mContext.getLangOpts());
        if (destination.isInvalid()) return true;
        auto text = clang::Lexer::getSourceText(
                        clang::CharSourceRange::getCharRange(first, begin),
                        sources,
                        mContext.getLangOpts()
        )
                        .trim()
                        .str();
        mMoves.push_back(
            {sources.getFileOffset(first), sources.getFileOffset(begin), sources.getFileOffset(destination), " " + text}
        );
        return true;
    }

    bool apply(std::string& code) {
        if (mMoves.empty()) return false;
        // Shared declaration specifiers can be visited for multiple declarators.
        std::ranges::sort(mMoves, {}, &Move::mBegin);
        auto duplicates = std::ranges::unique(mMoves, {}, &Move::mBegin);
        mMoves.erase(duplicates.begin(), duplicates.end());
        std::vector<TextEdit> edits;
        edits.reserve(mMoves.size() * 2);
        for (auto& move : mMoves) {
            edits.push_back({move.mBegin, move.mEnd - move.mBegin, {}});
            edits.push_back({move.mDestination, 0, move.mText});
        }
        TextEdit::apply(code, edits);
        return true;
    }
};

class CppEmitter {
private:
    clang::ASTUnit& mUnit;

    // System headers carry compiler pragmas and implementation macros that an AST
    // printer cannot reconstruct. Keep their include boundaries and print user code.
    native_data::Result<std::string> systemIncludes() const {
        auto& sources      = mUnit.getSourceManager();
        auto& preprocessor = mUnit.getPreprocessor();
        auto* record       = preprocessor.getPreprocessingRecord();
        if (!record) return std::unexpected("SDK AST has no preprocessing record");
        phmap::flat_hash_set<std::string> seen;
        std::string                       result;
        for (auto* entity : *record) {
            auto* include = llvm::dyn_cast<clang::InclusionDirective>(entity);
            if (!include || sources.isInSystemHeader(include->getSourceRange().getBegin())) continue;
            auto file = include->getFile();
            if (!file) continue;
            auto id = sources.translateFile(*file);
            if (id.isInvalid() || !sources.isInSystemHeader(sources.getLocForStartOfFile(id))) continue;
            auto path = pathValue(file->getName());
            if (!seen.insert(pathText(path)).second) continue;
            auto name = include->getFileName().str();
            if (pathValue(name).is_absolute()) {
                for (auto& directory : preprocessor.getHeaderSearchInfo().search_dir_range()) {
                    auto relative = path.lexically_relative(pathValue(directory.getName()));
                    if (!relative.empty() && !relative.is_absolute() && *relative.begin() != "..") {
                        auto candidate = pathText(relative);
                        if (candidate.size() < name.size()) name = std::move(candidate);
                    }
                }
            }
            if (name.find_first_of("\r\n<>") != std::string::npos)
                return std::unexpected("Cannot emit system header include path");
            result += "#include <" + name + ">\n";
        }
        return result;
    }

    void restoreCxxImports(std::string& code) const {
        // DeclPrinter spells C++ ImportDecl as Objective-C '@import'. Use tokens so
        // a string literal containing that spelling is never modified.
        auto                  location = clang::SourceLocation::getFromRawEncoding(1);
        clang::Lexer          lexer(location, mUnit.getLangOpts(), code.data(), code.data(), code.data() + code.size());
        std::vector<unsigned> offsets;
        clang::Token          token;
        do {
            lexer.LexFromRawLexer(token);
            auto offset = token.getLocation().getRawEncoding() - 1;
            // In C++ mode '@' is an unknown token rather than tok::at.
            if (token.getLength() != 1 || code[offset] != '@') continue;
            lexer.LexFromRawLexer(token);
            if (token.is(clang::tok::raw_identifier) && token.getRawIdentifier() == "import") offsets.push_back(offset);
        } while (!token.is(clang::tok::eof));
        for (auto offset : std::views::reverse(offsets)) code.erase(offset, 1);
    }

    // DeclPrinter omits the terminator for a brace-less linkage declaration.
    // A linkage block gives every contained declaration its normal terminator.
    static void normalize(clang::DeclContext* context) {
        std::vector<clang::Decl*> excluded;
        for (auto declaration : context->decls()) {
            // Header-module declarations are reconstructed below. Their implicit
            // imports must not introduce a second copy of those definitions.
            if (auto* import = llvm::dyn_cast<clang::ImportDecl>(declaration)) {
                if (!import->getImportedModule()->isNamedModule()) {
                    excluded.push_back(declaration);
                    continue;
                }
            }
            if (retainedDeclaration(declaration)) {
                excluded.push_back(declaration);
                continue;
            }
            if (auto linkage = llvm::dyn_cast<clang::LinkageSpecDecl>(declaration))
                if (!linkage->hasBraces()) linkage->setRBraceLoc(linkage->getEndLoc());
            // Instantiation declarations print through ExplicitInstantiationDecl.
            // Their underlying variables and implicit instances must stay hidden.
            if (auto specialization = llvm::dyn_cast<clang::VarTemplateSpecializationDecl>(declaration))
                if (specialization->getSpecializationKind() == clang::TSK_ImplicitInstantiation
                    || specialization->getSpecializationKind() == clang::TSK_ExplicitInstantiationDeclaration
                    || specialization->getSpecializationKind() == clang::TSK_ExplicitInstantiationDefinition)
                    specialization->setImplicit(true);
            if (auto templated = llvm::dyn_cast<clang::TemplateDecl>(declaration))
                if (auto nested = llvm::dyn_cast_or_null<clang::DeclContext>(templated->getTemplatedDecl()))
                    normalize(nested);
            if (auto nested = llvm::dyn_cast<clang::DeclContext>(declaration)) normalize(nested);
        }
        // DeclPrinter does not consistently suppress implicit namespaces and
        // templates. Detach retained header/module definitions from the print tree;
        // their AST nodes remain alive for references from user declarations.
        for (auto* declaration : excluded) context->removeDecl(declaration);
    }

public:
    explicit CppEmitter(clang::ASTUnit& unit) : mUnit(unit) {}

    native_data::Result<std::string> print(fs::path const& input, std::vector<std::string> const& arguments) const {
        auto includes = systemIncludes();
        if (!includes) return std::unexpected(includes.error());
        auto& context = mUnit.getASTContext();
        auto* root    = context.getTranslationUnitDecl();
        normalize(root);
        std::string              result = std::move(*includes);
        llvm::raw_string_ostream output(result);
        auto                     policy = context.getPrintingPolicy();
        policy.IncludeTagDefinition     = true;
        PackedRecords records(context);
        {
            TemplateVariables variables(context);
            variables.TraverseDecl(root);
            root->print(output, policy);
            if (auto repaired = variables.apply(result, policy); !repaired) return std::unexpected(repaired.error());
        }
        restoreCxxImports(result);

        // DeclPrinter also omits explicit inline variable specifiers. Reparse its
        // output to locate declarations by semantic identity rather than text search.
        // This first parse permits recoverable errors from inline static initializers.
        InlineVariables variables;
        variables.TraverseDecl(root);
        if (variables.mInvalid) return std::unexpected("Cannot identify inline SDK variables");
        if (!records.empty()) {
            auto parsed = parseCpp(input, arguments, result, false);
            if (!parsed) return std::unexpected(parsed.error());
            records.TraverseDecl((*parsed)->getASTContext().getTranslationUnitDecl());
            if (auto repaired = records.apply(result, policy); !repaired) return std::unexpected(repaired.error());
        }
        if (!variables.mIds.empty()) {
            auto parsed = parseCpp(input, arguments, result, false);
            if (!parsed) return std::unexpected(parsed.error());
            variables.mCollect = false;
            variables.TraverseDecl((*parsed)->getASTContext().getTranslationUnitDecl());
            if (variables.mInvalid || variables.mFound.size() != variables.mIds.size())
                return std::unexpected("Cannot locate emitted inline SDK variables");
            std::ranges::sort(variables.mOffsets, std::greater{});
            auto duplicates = std::ranges::unique(variables.mOffsets);
            variables.mOffsets.erase(duplicates.begin(), duplicates.end());
            for (auto offset : variables.mOffsets) result.insert(offset, "inline ");
        }
        return result;
    }
};

} // namespace

std::string Compilation::compilerVersion() { return clang::getClangFullVersion(); }

native_data::Result<Compilation::OrderedHeaders> Compilation::orderHeaders(
    fs::path const&                 input,
    std::vector<std::string> const& arguments,
    std::vector<fs::path>&          headers
) {
    std::vector<std::vector<size_t>> edges;
    std::vector<size_t>              order;
    for (;;) {
        auto state  = std::make_shared<HeaderDiagnosticsState>();
        auto parsed = parseCpp(input, arguments, {}, false, new HeaderDiagnostics(state));
        if (!parsed) return std::unexpected(state->mErrors.empty() ? parsed.error() : state->mErrors);
        if (!state->mFailed) {
            auto& diagnostics = (*parsed)->getDiagnostics();
            llvm::errs() << state->mDiagnostics;
            diagnostics.setClient(new Diagnostics, true);
            if (order.empty()) return OrderedHeaders{std::move(*parsed), false};
            std::vector<fs::path> result;
            result.reserve(headers.size());
            for (auto index : order) result.push_back(std::move(headers[index]));
            headers = std::move(result);
            return OrderedHeaders{std::move(*parsed), true};
        }
        if (edges.empty()) edges.resize(headers.size());
        auto& sources     = (*parsed)->getSourceManager();
        auto  headerIndex = [&](clang::SourceLocation location) -> std::optional<size_t> {
            if (location.isInvalid()) return {};
            auto file = sources.getFileID(sources.getFileLoc(location));
            while (file.isValid() && file != sources.getMainFileID()) {
                auto include = sources.getIncludeLoc(file);
                if (include.isInvalid()) return {};
                auto parent = sources.getFileID(include);
                if (parent == sources.getMainFileID()) {
                    // The entry file has one #include per line, in the current trial order.
                    auto line = sources.getSpellingLineNumber(include);
                    if (!line || line > headers.size()) return {};
                    return order.empty() ? line - 1 : order[line - 1];
                }
                file = parent;
            }
            return {};
        };
        bool changed{};
        for (auto& problem : state->mProblems) {
            auto definition = problem.mType->getDefinition();
            if (!definition) continue;
            auto dependency = headerIndex(definition->getLocation());
            if (!dependency) continue;
            for (auto location : problem.mLocations) {
                auto consumer = headerIndex(location);
                if (!consumer || consumer == dependency) continue;
                auto& outgoing = edges[*dependency];
                if (std::ranges::find(outgoing, *consumer) != outgoing.end()) continue;
                outgoing.push_back(*consumer);
                changed = true;
            }
        }
        if (!changed) return std::unexpected("Cannot resolve SDK header order:\n" + state->mErrors);
        std::vector<size_t> incoming(headers.size());
        for (auto& outgoing : edges)
            for (auto consumer : outgoing) ++incoming[consumer];
        order.clear();
        order.reserve(headers.size());
        std::vector<bool> emitted(headers.size());
        while (order.size() < headers.size()) {
            bool progress{};
            for (size_t index = 0; index < headers.size(); ++index) {
                if (emitted[index] || incoming[index]) continue;
                emitted[index] = true;
                order.push_back(index);
                for (auto consumer : edges[index]) --incoming[consumer];
                progress = true;
            }
            if (!progress) return std::unexpected("Cyclic SDK header definition dependencies:\n" + state->mErrors);
        }
        std::string code;
        for (auto index : order) code += "#include " + quoteText(pathText(headers[index])) + '\n';
        // Parse the actual final buffer so its size/timestamp remain valid when
        // this successful AST is serialized by compile().
        // Windows keeps the old input mapped until the failed AST is released.
        parsed->reset();
        writeText(input, code, true);
        llvm::outs() << "SDK_HEADER_ORDER_RETRY dependencies=" << state->mProblems.size() << '\n';
    }
}

native_data::Result<std::string>
Compilation::emitCpp(fs::path const& ast, fs::path const& overlay, std::vector<std::string> arguments) {
    auto buffer = llvm::MemoryBuffer::getFile(pathText(overlay));
    if (!buffer) return std::unexpected("Cannot read SDK virtual filesystem");
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> filesystem =
        llvm::vfs::getVFSFromYAML(std::move(*buffer), nullptr, pathText(overlay));
    if (!filesystem) return std::unexpected("Cannot restore SDK virtual filesystem");
    auto        diagnosticOptions = std::make_shared<clang::DiagnosticOptions>();
    Diagnostics printer;
    auto diagnostics = clang::CompilerInstance::createDiagnostics(*filesystem, *diagnosticOptions, &printer, false);
    clang::PCHContainerOperations containers;
    clang::HeaderSearchOptions    headerSearch;
    // ASTUnit's standalone loader does not read the driver's module mappings.
    // contextArguments provides physical paths for every named module import.
    for (auto& argument : arguments) {
        auto mapping = llvm::StringRef(argument);
        if (!mapping.consume_front("-fmodule-file=")) continue;
        auto [name, path] = mapping.split('=');
        if (!path.empty()) headerSearch.PrebuiltModuleFiles[name.str()] = path.str();
    }
    auto unit = clang::ASTUnit::LoadFromASTFile(
        pathText(ast),
        containers.getRawReader(),
        clang::ASTUnit::LoadEverything,
        filesystem,
        diagnosticOptions,
        diagnostics,
        {},
        headerSearch
    );
    if (!unit || diagnostics->hasErrorOccurred()) return std::unexpected("Cannot read archived SDK AST");

    for (size_t index = 0; index < arguments.size();) {
        // Forced headers are part of the emitted TU already, including external
        // PCHs expanded into -include by the implicit-module rebuild path.
        if ((arguments[index] == "-include-pch" || arguments[index] == "-include") && index + 1 < arguments.size())
            arguments.erase(arguments.begin() + index, arguments.begin() + index + 2);
        else ++index;
    }
    arguments.insert(arguments.end(), {"-x", "c++"});
    auto input  = overlay.parent_path() / "emitted.cpp";
    auto result = CppEmitter(*unit).print(input, arguments);
    if (!result) return result;
    // Each validation parse owns its own AST. Release the previous one first.
    unit.reset();
    {
        auto validated = parseCpp(input, arguments, *result);
        if (!validated) return std::unexpected("Emitted C++ validation failed: " + validated.error());
        RightQualifiers qualifiers((*validated)->getASTContext());
        qualifiers.TraverseDecl((*validated)->getASTContext().getTranslationUnitDecl());
        if (!qualifiers.apply(*result)) return result;
    }
    auto qualified = parseCpp(input, arguments, *result);
    if (!qualified) return std::unexpected("Emitted C++ qualifier validation failed: " + qualified.error());
    return result;
}

namespace {
class DirectiveReader {
private:
    using DirectiveKind = native_data::Directive::Kind;
    struct Includes {
        phmap::flat_hash_map<unsigned, uint32_t> mLines;
        uint32_t                                 mNext{};
    };

    clang::ASTUnit&           mUnit;
    llvm::StringMap<Includes> mIncludes;

    static DirectiveKind kind(llvm::StringRef name) {
        return llvm::StringSwitch<DirectiveKind>(name)
            .Case("define", DirectiveKind::Define)
            .Case("undef", DirectiveKind::Undef)
            .Case("include", DirectiveKind::Include)
            .Case("if", DirectiveKind::If)
            .Case("ifdef", DirectiveKind::Ifdef)
            .Case("ifndef", DirectiveKind::Ifndef)
            .Case("elif", DirectiveKind::Elif)
            .Case("elifdef", DirectiveKind::Elifdef)
            .Case("elifndef", DirectiveKind::Elifndef)
            .Case("else", DirectiveKind::Else)
            .Case("endif", DirectiveKind::Endif)
            .Case("error", DirectiveKind::Error)
            .Case("warning", DirectiveKind::Warning)
            .Default(DirectiveKind::Unsupported);
    }

public:
    explicit DirectiveReader(clang::ASTUnit& unit) : mUnit(unit) {
        auto& sources = unit.getSourceManager();
        for (auto* entity : *unit.getPreprocessor().getPreprocessingRecord()) {
            auto* include = llvm::dyn_cast<clang::InclusionDirective>(entity);
            if (!include || !include->getFile()) continue;
            auto location = sources.getSpellingLoc(include->getSourceRange().getBegin());
            auto file     = sources.getFileEntryRefForID(sources.getFileID(location));
            if (!file) continue;
            auto& includes = mIncludes[file->getName()];
            includes.mLines.try_emplace(sources.getSpellingLineNumber(location), includes.mNext++);
        }
    }

    // The detailed preprocessing record only contains active directives. Lex the
    // physical buffer once to keep skipped macro arms, #undef and lexical order.
    // Each contiguous C++ region has an insertion point in the directive list.
    native_data::DirectiveList read(clang::FileID file, llvm::StringRef filename, llvm::StringRef bytes) {
        auto&          sources  = mUnit.getSourceManager();
        auto&          language = mUnit.getLangOpts();
        auto           source   = mIncludes.find(filename);
        Includes const empty;
        auto&          includes = source == mIncludes.end() ? empty.mLines : source->second.mLines;
        clang::Lexer   lexer(sources.getLocForStartOfFile(file), language, bytes.begin(), bytes.begin(), bytes.end());
        native_data::DirectiveList result;
        clang::Token               token;
        lexer.LexFromRawLexer(token);
        while (!token.is(clang::tok::eof)) {
            auto line = sources.getSpellingLineNumber(token.getLocation());
            if (!token.isAtStartOfLine() || !token.is(clang::tok::hash)) {
                result.push_back({DirectiveKind::Declarations, line, 0, {}});
                do {
                    lexer.LexFromRawLexer(token);
                } while (!token.is(clang::tok::eof) && !(token.isAtStartOfLine() && token.is(clang::tok::hash)));
                continue;
            }
            lexer.LexFromRawLexer(token);
            if (token.isAtStartOfLine() || token.is(clang::tok::eof)) continue;
            auto                   name = clang::Lexer::getSpelling(token, sources, language);
            native_data::Directive directive{kind(name), line, 0, {}};
            lexer.LexFromRawLexer(token);
            while (!token.is(clang::tok::eof) && !token.isAtStartOfLine()) {
                if (!directive.mOperand.empty() && token.hasLeadingSpace()) directive.mOperand += ' ';
                directive.mOperand += clang::Lexer::getSpelling(token, sources, language);
                lexer.LexFromRawLexer(token);
            }
            if (name == "pragma" && directive.mOperand == "once") {
                directive.mKind = DirectiveKind::PragmaOnce;
                directive.mOperand.clear();
            } else if (name == "pragma") {
                directive.mKind = DirectiveKind::Pragma;
            } else if (directive.mKind == DirectiveKind::Include) {
                if (!directive.mOperand.starts_with('"') && !directive.mOperand.starts_with('<')) {
                    directive.mKind = DirectiveKind::MacroInclude;
                } else if (auto found = includes.find(line); found != includes.end()) {
                    directive.mIncludeIndex = found->second;
                    directive.mOperand.clear();
                } else {
                    directive.mKind = DirectiveKind::ConditionalInclude;
                }
            } else if (directive.mKind == DirectiveKind::Unsupported) {
                directive.mOperand = "unsupported preprocessing directive: " + name;
            }
            result.push_back(std::move(directive));
        }
        return result;
    }
};
} // namespace

native_data::Result<Compilation> Compilation::compile(
    fs::path const&                              input,
    fs::path const&                              ast,
    std::vector<std::string> const&              arguments,
    std::vector<std::string> const&              imported,
    Mode                                         mode,
    native_data::SymbolCache*                    generationCache,
    std::function<void(std::string_view)> const& progress,
    std::unique_ptr<clang::ASTUnit>              unit,
    fs::path const&                              nativeParent
) {
    if (!unit) {
        auto parsed = parseCpp(input, arguments);
        if (!parsed) return std::unexpected(parsed.error());
        unit = std::move(*parsed);
    }
    Compilation result;
    result.mCompiler = compilerVersion();
    result.mTarget   = unit->getASTContext().getTargetInfo().getTriple().str();
    if (auto reader = unit->getASTReader()) {
        for (auto& module : reader->getModuleManager()) {
            llvm::SmallString<256> absolute(module.FileName.str());
            unit->getFileManager().makeAbsolutePath(absolute, true);
            auto path   = pathValue(absolute.str()).lexically_normal();
            auto status = unit->getFileManager().getVirtualFileSystem().status(absolute);
            if (!status) return std::unexpected("Cannot read compiler artifact: " + pathText(path));
            auto                   time = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              status->getLastModificationTime().time_since_epoch()
            )
                                              .count();
            llvm::SmallString<256> source(module.ActualOriginalSourceFileName);
            if (!source.empty()) unit->getFileManager().makeAbsolutePath(source, true);
            result.mArtifacts.push_back(
                {pathText(path),
                 {},
                 source.empty() ? std::string{} : pathText(pathValue(source.str()).lexically_normal()),
                 module.ModuleName,
                 time,
                 module.StandardCXXModule,
                 module.FileName.getImplicitModuleSuffixLength() != 0,
                 {}}
            );
            for (auto* dependency : module.Imports) {
                llvm::SmallString<256> name(dependency->FileName.str());
                unit->getFileManager().makeAbsolutePath(name, true);
                result.mArtifacts.back().mImports.push_back(pathText(pathValue(name.str()).lexically_normal()));
            }
            // Context already retains the native parent's complete source and
            // artifact closure. External PCHs/modules still need every input.
            if (path == nativeParent) continue;
            // Imported AST buffers are lazy. Load every input before enumerating
            // SourceManager so unused PCH headers and module maps survive restore.
            reader->visitInputFiles(module, true, true, [&](auto& file, bool) {
                if (auto entry = file.getFile()) {
                    llvm::SmallString<256> name(entry->getName());
                    unit->getFileManager().makeAbsolutePath(name, true);
                    result.mCompilerInputs.insert(pathText(pathValue(name.str()).lexically_normal()));
                    auto& manager = unit->getSourceManager();
                    if (manager.translateFile(*entry).isInvalid())
                        manager.createFileID(*entry, {}, clang::SrcMgr::C_User);
                }
            });
        }
    }
    if (progress) progress("Indexing declarations");
    if (mode != Mode::AstOnly) result.mReflection.collectTranslationUnit(*unit, imported, generationCache);
    if (unit->getDiagnostics().hasErrorOccurred()) return std::unexpected("Cannot index the SDK declarations");
    if (progress) progress("Saving AST and collecting sources");
    fs::path         syntaxSpill;
    llvm::scope_exit cleanupSyntax([&] {
        if (syntaxSpill.empty()) return;
        std::error_code ignored;
        fs::remove(syntaxSpill, ignored);
    });
    // Keep reflection buffers out of the AST writer's peak. Small generations
    // remain in memory; the scratch format never becomes a distribution artifact.
    constexpr size_t syntaxMemoryLimit = 64u << 20;
    if (result.mReflection.mSyntax.size() > syntaxMemoryLimit / sizeof(native_data::CollectedSyntaxNode)) {
        int                    descriptor{};
        llvm::SmallString<256> temporary;
        if (auto error = llvm::sys::fs::createUniqueFile(
                pathText(ast.parent_path() / "syntax-%%%%%%.tmp"),
                descriptor,
                temporary
            ))
            return std::unexpected("Cannot create temporary syntax file: " + error.message());
        syntaxSpill = pathValue(temporary.str());
        {
            llvm::raw_fd_ostream stream(descriptor, true);
            stream.close();
        }
        if (auto saved = result.mReflection.writeSyntax(syntaxSpill); !saved) return std::unexpected(saved.error());
        mi_collect(true);
    }
    if (unit->Save(pathText(ast))) return std::unexpected("Cannot serialize the SDK AST");
    // A rebuilt dependency PCH has no source sections of its own.
    if (mode == Mode::AstOnly) return result;
    auto&                          sources = unit->getSourceManager();
    std::optional<DirectiveReader> directives;
    if (mode == Mode::MetadataWithDirectives) directives.emplace(*unit);
    phmap::flat_hash_set<std::string_view> importedFiles;
    importedFiles.reserve(imported.size());
    for (auto& path : imported) importedFiles.insert(path);
    auto            cache = ast.parent_path() / "source-cache";
    std::error_code cacheError;
    fs::remove_all(cache, cacheError);
    bool   cacheCreated{};
    size_t cacheIndex{};
    for (auto iterator = sources.fileinfo_begin(); iterator != sources.fileinfo_end(); ++iterator) {
        auto                   file = iterator->first;
        llvm::SmallString<256> absolute(file.getName());
        unit->getFileManager().makeAbsolutePath(absolute, true);
        auto path = pathValue(absolute.str()).lexically_normal();
        if (!importedFiles.empty() && importedFiles.contains(pathText(path))) continue;
        auto fileId = sources.translateFile(file);
        if (fileId.isInvalid()) continue;
        auto status = unit->getFileManager().getVirtualFileSystem().status(file.getName());
        if (!status) return std::unexpected("Cannot read SDK source timestamp: " + pathText(path));
        auto modified =
            std::chrono::duration_cast<std::chrono::nanoseconds>(status->getLastModificationTime().time_since_epoch())
                .count();
        std::error_code fileError;
        auto&           source = result.mFiles.emplace_back(SourceFile{path, std::move(path), modified, {}});
        // The archive streams regular inputs directly. Only virtual files need a temporary copy.
        bool spill = !fs::is_regular_file(source.mFile, fileError) || fileError;
        if (!spill && !directives) continue;
        auto contents = sources.getBufferDataOrNone(fileId);
        if (!contents) return std::unexpected("Cannot read SDK source: " + pathText(source.mPath));
        if (spill) {
            if (!cacheCreated) {
                fs::create_directories(cache);
                cacheCreated = true;
            }
            source.mFile = cache / (std::to_string(cacheIndex++) + ".source");
            std::ofstream output(source.mFile, std::ios::binary | std::ios::trunc);
            if (!output) return std::unexpected("Cannot write SDK source cache: " + pathText(source.mFile));
            output.write(contents->data(), std::streamsize(contents->size()));
            output.close();
            if (!output) return std::unexpected("Cannot write SDK source cache: " + pathText(source.mFile));
        }
        if (directives) source.mDirectives = directives->read(fileId, file.getName(), *contents);
    }
    std::ranges::sort(result.mFiles, {}, &SourceFile::mPath);
    if (!syntaxSpill.empty()) {
        // Source locations/directives have been captured. Release the compiler
        // before rebuilding the compact reflection buffer from bounded frames.
        directives.reset();
        unit.reset();
        if (auto loaded = result.mReflection.readSyntax(syntaxSpill); !loaded) return std::unexpected(loaded.error());
    }
    return result;
}

} // namespace lr::native::generate
