//===- SafeCHot.cpp - Check many small programs, reading headers once -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A test tool. The Safe C gates check thousands of programs of a few lines,
// and nearly all the time goes to starting the compiler and reading the same
// headers. This reads them once, then forks for each program, so nothing one
// program does can reach the next. clang/utils/safe-c/hot.ts runs it.
//
//   safe-c-hot INCLUDES -- <cc1 arguments>
//
// INCLUDES is a file of #include lines. Each line of standard input is
// "program<TAB>output": a file with the program after its #include lines, and
// where its messages go. For each, one line is printed: the exit status, or 128
// plus the signal. If the #include lines have an error, nothing is printed.
//
//===----------------------------------------------------------------------===//

#include "clang/AST/ASTConsumer.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendPluginRegistry.h"
#include "clang/Frontend/TextDiagnosticBuffer.h"
#include "clang/FrontendTool/Utils.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/Pragma.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace clang;

// The main file: the #include lines, a pragma, then room for a program.
static std::vector<char> Main;
static size_t IncludesSize;
// The lexer reads all of it for each program, so no more than small programs
// need. A larger one is reported as status 127.
static constexpr size_t Room = 1 << 16;

namespace {
/// Reached once the headers are parsed. The parent stays here and forks; each
/// child writes its program where the pragma was and goes on parsing.
struct ForkHere : PragmaHandler {
  bool Reached = false;
  ForkHere() : PragmaHandler("fp") {}

  void HandlePragma(Preprocessor &PP, PragmaIntroducer, Token &Tok) override {
    while (Tok.isNot(tok::eod))
      PP.LexUnexpandedToken(Tok);
    // A program's own '#pragma GCC fp' is ignored, as Clang ignores it.
    if (Reached)
      return;
    Reached = true;
    // A child would report failure for an error that isn't its program's.
    if (PP.getDiagnostics().hasErrorOccurred())
      _exit(1);
    std::string Line;
    while (std::getline(std::cin, Line)) {
      size_t Tab = Line.find('\t');
      pid_t Child = fork();
      if (Child == 0) {
        become(PP, Line.substr(0, Tab), Line.substr(Tab + 1));
        return;
      }
      int Status = 0;
      if (Child < 0 || waitpid(Child, &Status, 0) != Child)
        _exit(1);
      std::cout << (WIFEXITED(Status) ? WEXITSTATUS(Status)
                                      : 128 + WTERMSIG(Status))
                << std::endl;
    }
    _exit(0);
  }

  static void become(Preprocessor &PP, const std::string &Program,
                     const std::string &Output) {
    int In = open(Program.c_str(), O_RDONLY);
    int Out = open(Output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int Null = open("/dev/null", O_RDWR);
    char *Text = Main.data() + IncludesSize;
    std::fill_n(Text, std::min<size_t>(Room, 64), '\n'); // the pragma
    ssize_t Size = In < 0 ? -1 : read(In, Text, Room);
    if (Out < 0 || Null < 0 || Size < 0 || size_t(Size) == Room)
      _exit(127);
    dup2(Null, 0);
    dup2(Null, 1);
    dup2(Out, 2);
    // Drop the line table and the last lookup: both are for the old text.
    SourceManager &SM = PP.getSourceManager();
    SM.getLineNumber(PP.getPredefinesFileID(), 0);
    SM.getSLocEntry(SM.getMainFileID())
        .getFile()
        .getContentCache()
        .SourceLineCache = SrcMgr::LineOffsetMapping();
    static_cast<Lexer *>(PP.getCurrentFileLexer())->seek(IncludesSize, true);
  }
};

/// Safe C refuses a pragma it has no rule for. It allows 'GCC fp', and Clang
/// has no handler for that one, so it is free to use here.
struct AddForkHere : PluginASTAction {
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI,
                                                 llvm::StringRef) override {
    CI.getPreprocessor().AddPragmaHandler("GCC", new ForkHere);
    return std::make_unique<ASTConsumer>();
  }
  bool ParseArgs(const CompilerInstance &,
                 const std::vector<std::string> &) override {
    return true;
  }
  ActionType getActionType() override { return AddBeforeMainAction; }
};
} // namespace

static FrontendPluginRegistry::Add<AddForkHere> X("safe-c-hot", "");

int main(int argc, const char **argv) {
  if (argc < 4 || llvm::StringRef(argv[2]) != "--") {
    llvm::errs() << "usage: safe-c-hot INCLUDES -- <cc1 arguments>\n";
    return 2;
  }
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();

  auto Includes = llvm::MemoryBuffer::getFile(argv[1]);
  if (!Includes) {
    llvm::errs() << "cannot read " << argv[1] << "\n";
    return 2;
  }
  std::string Text = (*Includes)->getBuffer().str();
  IncludesSize = Text.size();
  Text += "#pragma GCC fp\n";
  Main.assign(IncludesSize + Room + 1, '\n');
  std::copy(Text.begin(), Text.end(), Main.begin());
  Main.back() = 0;

  DiagnosticOptions Opts;
  TextDiagnosticBuffer Errors;
  DiagnosticsEngine Diags(DiagnosticIDs::create(), Opts, &Errors,
                          /*ShouldOwnClient=*/false);
  auto Invocation = std::make_shared<CompilerInvocation>();
  if (!CompilerInvocation::CreateFromArgs(
          *Invocation, llvm::ArrayRef(argv + 3, argv + argc), Diags, argv[0]))
    return 2;
  // The main file has a real path: the ownership check needs a file entry.
  FrontendOptions &FO = Invocation->getFrontendOpts();
  InputKind Kind = FO.Inputs[0].getKind();
  FO.Inputs.clear();
  FO.Inputs.emplace_back(argv[1], Kind);
  Invocation->getPreprocessorOpts().addRemappedFile(
      argv[1], llvm::MemoryBuffer::getMemBuffer(
                   llvm::StringRef(Main.data(), Main.size() - 1), argv[1])
                   .release());

  CompilerInstance CI(Invocation);
  CI.createVirtualFileSystem();
  CI.createDiagnostics();
  bool Ok = ExecuteCompilerInvocation(&CI);
  llvm::errs().flush();
  _exit(Ok ? 0 : 1);
}
