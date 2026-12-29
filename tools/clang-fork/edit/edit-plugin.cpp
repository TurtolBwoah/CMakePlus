// The Clang side of `function_edits` (docs/design/adr-012-function-edits.md).
//
//   -fplugin=edit-plugin.so -fplugin-arg-kestrel_edit-record=<file>
// compiles as always, and writes down the functions of the source:
//   F <name> <body> <end> <editable>   offsets in the source: of the name, of { and after }
//   P <offset>                         something here depends on its line number
//   N <offset>                         something here uses __COUNTER__
//   U <word>                           clang warns when nothing uses this any more
//   Q <symbol> <called>                a function that cannot throw; 1: callers here rely on that
//
//   ... -fplugin-arg-kestrel_edit-record=<file> -fplugin-arg-kestrel_edit-parse=<from>-<to>[,...]
// parses the bodies of only those functions of the source whose name is in one
// of the ranges, and declares the others:
//   C <symbol>    of a function that was parsed; one line per function
//   S <symbol>    of one that was not, although something uses it
//   T <symbol> <symbol>...    a parsed one may throw because of what these do; "?" is something else
//   O <symbol>                a thing inside a parsed one: a static variable, a lambda, what is made for them
//   L <symbol>                one with a lambda outside functions, which clang numbers in the order of their use
//   A <symbol> <symbol>    the same code under two names, of which the object may have only one
//
// The last line is "end". There is none after something that Windhover should not rely on.
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Mangle.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include "clang/Lex/MacroInfo.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/Demangle/Demangle.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>
#include <set>

using namespace clang;

namespace {

struct Options {
    std::string record;
    std::vector<std::pair<unsigned, unsigned>> parse;
    bool only = false;
};

// The offset in the source; nullopt elsewhere.
std::optional<unsigned> offsetOf(const SourceManager& sm, SourceLocation l) {
    const auto at = sm.getDecomposedLoc(sm.getExpansionLoc(l));
    if (l.isInvalid() || at.first != sm.getMainFileID()) return std::nullopt;
    return at.second;
}

// Whether an edit of its body stays in the function: nothing else looks into it, and it has one symbol.
bool editable(const FunctionDecl* f) {
    return !f->getDescribedFunctionTemplate() && !f->isDependentContext() && !f->isFunctionTemplateSpecialization() &&
           f->getTemplateSpecializationKind() == TSK_Undeclared && !f->isConstexpr() && !f->hasAttr<AlwaysInlineAttr>() &&
           !f->hasAttr<GNUInlineAttr>() && !f->hasAttr<NakedAttr>() && !f->hasAttr<AliasAttr>() && !f->isMultiVersion() &&
           !f->getDeclaredReturnType()->getContainedDeducedType();
}

class Lines : public PPCallbacks {
public:
    Lines(const SourceManager& sm, std::vector<unsigned>& lines, std::vector<unsigned>& counters) : sm_(sm), lines_(lines), counters_(counters) {}
    void MacroExpands(const Token& name, const MacroDefinition&, SourceRange, const MacroArgs*) override {
        const auto* word = name.getIdentifierInfo();
        auto* found = word->isStr("__LINE__") ? &lines_ : word->isStr("__COUNTER__") ? &counters_ : nullptr;
        if (!found) return;
        if (const auto at = offsetOf(sm_, name.getLocation())) found->push_back(*at);
    }

private:
    const SourceManager& sm_;
    std::vector<unsigned>&lines_, &counters_;
};

class Recorder : public RecursiveASTVisitor<Recorder> {
public:
    Recorder(ASTContext& ctx, llvm::raw_ostream& out, std::vector<unsigned>& lines) : sm_(ctx.getSourceManager()), out_(out), lines_(lines) {}
    [[nodiscard]] bool shouldVisitTemplateInstantiations() const { return true; }
    [[nodiscard]] bool shouldVisitImplicitCode() const { return true; }
    bool VisitSourceLocExpr(SourceLocExpr* e) {
        if (const auto at = offsetOf(sm_, e->getLocation())) lines_.push_back(*at);
        return true;
    }
    // A default argument or member value has the line of who uses it.
    bool TraverseCXXDefaultArgExpr(CXXDefaultArgExpr* e, DataRecursionQueue* = nullptr) { return used(e->getUsedLocation(), e->getExpr()); }
    bool TraverseCXXDefaultInitExpr(CXXDefaultInitExpr* e, DataRecursionQueue* = nullptr) { return used(e->getUsedLocation(), e->getExpr()); }
    bool TraverseParmVarDecl(ParmVarDecl* p) {
        const auto before = lines_.size();
        RecursiveASTVisitor::TraverseParmVarDecl(p);
        lines_.resize(before);
        return true;
    }
    bool VisitNamedDecl(NamedDecl* d) {
        const auto* field = dyn_cast<FieldDecl>(d);
        const auto* var = dyn_cast<VarDecl>(d);
        if ((field && field->getAccess() == AS_private) || ((var ? var->isFileVarDecl() : isa<FunctionDecl>(d)) && !d->isExternallyVisible()))
            if (const auto* word = d->getIdentifier(); word && offsetOf(sm_, d->getLocation())) out_ << "U " << word->getName() << '\n';
        return true;
    }
    bool VisitFunctionDecl(FunctionDecl* f) {
        if (!f->doesThisDeclarationHaveABody() || f->isImplicit() || f->isDefaulted() || f->isTemplateInstantiation()) return true;
        const auto name = offsetOf(sm_, f->getLocation()), from = offsetOf(sm_, f->getBody()->getBeginLoc()), to = offsetOf(sm_, f->getBody()->getEndLoc());
        if (!name || !from || !to) return true;
        // A function that a macro writes has no body in the text; `try` and what it catches count as one that cannot be edited.
        const bool plain = isa<CompoundStmt>(f->getBody()) && f->getBody()->getBeginLoc().isFileID() && f->getBody()->getEndLoc().isFileID();
        if (plain) out_ << "F " << *name << ' ' << *from << ' ' << *to + 1 << ' ' << editable(f) << '\n';
        return true;
    }

private:
    bool used(SourceLocation l, const Expr* e) {
        if (const auto at = offsetOf(sm_, l); at && holdsLine(e)) lines_.push_back(*at);
        return true;
    }
    static bool holdsLine(const Stmt* s) {
        if (!s) return false;
        if (isa<SourceLocExpr>(s)) return true;
        return llvm::any_of(s->children(), holdsLine);
    }
    const SourceManager& sm_;
    llvm::raw_ostream& out_;
    std::vector<unsigned>& lines_;
};

// Writes what is known once there is code: the end of the record.
struct Code : llvm::PassInfoMixin<Code> {
    Code(Options o, std::shared_ptr<std::vector<std::string>> parsed) : o_(std::move(o)), parsed_(std::move(parsed)) {}
    static bool isRequired() { return true; }
    llvm::PreservedAnalyses run(llvm::Module& m, llvm::ModuleAnalysisManager&) {
        std::error_code ec;
        llvm::raw_fd_ostream out(o_.record, ec, llvm::sys::fs::OF_Append);
        if (o_.only) names(m, out);
        for (const auto& f : m) {
            if (f.isDeclaration()) continue;
            if (!o_.only && f.doesNotThrow()) {
                const bool called = llvm::any_of(f.users(), [&](const llvm::User* u) {
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(u);
                    return call && call->getCalledFunction() == &f;
                });
                out << "Q " << f.getName() << ' ' << called << '\n';
            }
            if (!o_.only || f.doesNotThrow()) continue;
            out << "T " << f.getName();
            for (const auto& block : f)
                for (const auto& i : block) {
                    if (!i.mayThrow(true)) continue;
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(&i);
                    const auto* to = call ? call->getCalledFunction() : nullptr;
                    out << ' ' << (to ? to->getName() : "?");
                }
            out << '\n';
        }
        out << "end\n";
        return llvm::PreservedAnalyses::all();
    }
    void names(const llvm::Module& m, llvm::raw_ostream& out) const {
        std::vector<std::string> inside;
        for (const auto& p : *parsed_) inside.push_back(llvm::demangle(p) + "::");
        for (const auto& v : m.global_values()) {
            const auto name = v.getName();
            const bool lambda = name.contains("$_");
            if (!lambda && !name.substr(std::min<std::size_t>(2, name.size())).contains('Z')) continue;
            // Compared as text, since a mangled name in another says what it repeats in other ways.
            const auto text = llvm::demangle(name.str());
            if (text == name) {  // LLVM cannot read some of its own names of generic lambdas
                const bool own = llvm::any_of(*parsed_, [&](const std::string& p) { return llvm::StringRef(p).starts_with("_Z") && name.contains("Z" + p.substr(2) + "E"); });
                if (own || lambda) out << (own ? "O " : "L ") << name << '\n';
                continue;
            }
            bool own = llvm::any_of(inside, [&](const std::string& i) { return text.find(i) != std::string::npos; });
            // `f()::$_0`, `f() const::$_0`, `f() &::$_0`: inside a function. A number stands for one lambda, also where it is repeated.
            std::set<std::string> all, local;
            for (auto at = text.find("$_"); at != std::string::npos; at = text.find("$_", at + 1)) {
                const auto word = text.substr(at, text.find_first_not_of("0123456789", at + 2) - at);
                all.insert(word);
                if (at >= 3 && text.compare(at - 2, 2, "::") == 0 && llvm::StringRef(")t&").contains(text[at - 3])) local.insert(word);
            }
            own |= !local.empty();
            const bool outside = all != local;
            if (outside) out << "L " << name << '\n';
            else if (own) out << "O " << name << '\n';
        }
    }

    Options o_;
    std::shared_ptr<std::vector<std::string>> parsed_;
};

class EditConsumer : public ASTConsumer {
public:
    EditConsumer(CompilerInstance& ci, Options o, std::shared_ptr<std::vector<std::string>> names) : o_(std::move(o)), names_(std::move(names)) {
        ci.getPreprocessor().addPPCallbacks(std::make_unique<Lines>(ci.getSourceManager(), lines_, counters_));
    }

    bool shouldSkipFunctionBody(Decl* d) override {
        auto* f = o_.only ? d->getAsFunction() : nullptr;
        if (!f) return false;
        const auto at = offsetOf(f->getASTContext().getSourceManager(), f->getLocation());
        if (!at) return false;
        const bool parse = llvm::any_of(o_.parse, [&](const auto& r) { return *at >= r.first && *at < r.second; });
        // (Inside a function that is parsed: `parse` too, since the ranges end with the body.)
        if (!editable(f)) return false;
        if (!parse) {
            skipped_.push_back(f);
            return true;
        }
        // There is code for it even if nothing that is parsed uses it.
        if (!f->getParentFunctionOrMethod() && !f->hasAttr<UsedAttr>()) f->addAttr(UsedAttr::CreateImplicit(f->getASTContext()));
        parsed_.push_back(f);
        return false;
    }
    bool HandleTopLevelDecl(DeclGroupRef g) override {
        if (!o_.only) top_.insert(top_.end(), g.begin(), g.end());
        else for (auto* d : g) use(d);
        return true;
    }
    void HandleTranslationUnit(ASTContext& ctx) override {
        std::error_code ec;
        llvm::raw_fd_ostream out(o_.record, ec);
        if (ec || ctx.getDiagnostics().hasErrorOccurred()) return;
        if (o_.only) {
            ASTNameGenerator names(ctx);
            const auto print = [&](char what, const FunctionDecl* f) {
                out << what;
                const auto all = names.getAllManglings(f);
                for (const auto& n : all) out << ' ' << n;
                if (all.empty()) out << ' ' << names.getName(f);
                if (what == 'C') names_->insert(names_->end(), all.begin(), all.end());
                if (what == 'C' && all.empty()) names_->push_back(names.getName(f));
                out << '\n';
                // The complete and the base object constructor or destructor.
                if (!isa<CXXConstructorDecl, CXXDestructorDecl>(f) || cast<CXXMethodDecl>(f)->getParent()->getNumVBases()) return;
                for (const auto& a : all)
                    for (const auto& b : all)
                        if (const auto at = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
                            a.size() == b.size() && at.first != a.end() && *at.first == '1' && *at.second == '2')
                            out << "A " << a << ' ' << b << '\n';
            };
            for (const auto* f : parsed_)
                if (!f->getParentFunctionOrMethod()) print('C', f);
            for (const auto* f : skipped_)
                if (f->isUsed(false) || f->isReferenced()) print('S', f);
        } else {
            Recorder r(ctx, out, lines_);
            const auto& sm = ctx.getSourceManager();
            for (auto* d : top_)
                if (offsetOf(sm, d->getLocation()) || offsetOf(sm, d->getBeginLoc())) r.TraverseDecl(d);
            llvm::sort(lines_);
            lines_.erase(llvm::unique(lines_), lines_.end());
            for (const auto at : lines_) out << "P " << at << '\n';
        }
        for (const auto at : counters_) out << "N " << at << '\n';
    }

private:
    // Whoever uses a variable may not be parsed: no warning that nobody does.
    void use(Decl* d) {
        if (auto* v = dyn_cast<VarDecl>(d); v && !v->isExternallyVisible() && offsetOf(v->getASTContext().getSourceManager(), v->getLocation())) v->setIsUsed();
        if (isa<NamespaceDecl, LinkageSpecDecl>(d))
            for (auto* inner : cast<DeclContext>(d)->decls()) use(inner);
    }

    Options o_;
    std::shared_ptr<std::vector<std::string>> names_;  // of the parsed functions
    std::vector<Decl*> top_;
    std::vector<const FunctionDecl*> parsed_, skipped_;
    std::vector<unsigned> lines_, counters_;
};

class EditAction : public PluginASTAction {
    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance& ci, llvm::StringRef) override {
        if (o_.only) ci.getFrontendOpts().SkipFunctionBodies = true;
        const auto names = std::make_shared<std::vector<std::string>>();
        ci.getCodeGenOpts().PassBuilderCallbacks.push_back([o = o_, names](llvm::PassBuilder& b) {
            b.registerPipelineStartEPCallback([o, names](llvm::ModulePassManager& passes, llvm::OptimizationLevel) { passes.addPass(Code(o, names)); });
        });
        return std::make_unique<EditConsumer>(ci, o_, names);
    }
    bool ParseArgs(const CompilerInstance&, const std::vector<std::string>& args) override {
        for (llvm::StringRef a : args) {
            if (a.consume_front("record=")) o_.record = a.str();
            else if (a.consume_front("parse=")) {
                o_.only = true;
                while (!a.empty()) {
                    std::pair<unsigned, unsigned> r;
                    if (a.consumeInteger(10, r.first) || !a.consume_front("-") || a.consumeInteger(10, r.second)) return false;
                    a.consume_front(",");
                    o_.parse.push_back(r);
                }
            } else return false;
        }
        return true;
    }
    ActionType getActionType() override { return AddBeforeMainAction; }

    Options o_;
};

const FrontendPluginRegistry::Add<EditAction> kEdit("kestrel_edit", "Windhover's function edits");

}  // namespace
