// -skip-function-bodies + SHARD="k/n": parse only every n-th main-file function body.
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include <cstdlib>
#include <cstdio>
using namespace clang;
struct C : ASTConsumer {
  int k = 0, n = 1, i = 0;
  C() { if (auto *s = getenv("SHARD")) sscanf(s, "%d/%d", &k, &n); }
  bool shouldSkipFunctionBody(Decl *D) override {
    auto *F = D->getAsFunction();
    if (!F || F->getDescribedFunctionTemplate() || F->isDependentContext() || F->hasAttr<AlwaysInlineAttr>()) return false;
    auto &SM = F->getASTContext().getSourceManager();
    if (!SM.isInMainFile(SM.getExpansionLoc(F->getLocation()))) return false;
    return n == 0 || i++ % n != k;
  }
};
struct A : PluginASTAction {
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &, llvm::StringRef) override { return std::make_unique<C>(); }
  bool ParseArgs(const CompilerInstance &, const std::vector<std::string> &) override { return true; }
  ActionType getActionType() override { return AddBeforeMainAction; }
};
static FrontendPluginRegistry::Add<A> X("shard", "");
