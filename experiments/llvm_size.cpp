#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
using namespace llvm;
extern "C" { void LLVMInitializeAArch64TargetInfo();void LLVMInitializeAArch64Target();void LLVMInitializeAArch64TargetMC();void LLVMInitializeAArch64AsmPrinter();}
int main(int c,char**v){LLVMInitializeAArch64TargetInfo();LLVMInitializeAArch64Target();LLVMInitializeAArch64TargetMC();LLVMInitializeAArch64AsmPrinter();
 LLVMContext C;SMDiagnostic e;auto M=parseIRFile(v[1],e,C);std::string s;auto*T=TargetRegistry::lookupTarget("aarch64-linux-android29",s);
 std::unique_ptr<TargetMachine> TM(T->createTargetMachine("aarch64-linux-android29","cortex-x1","",TargetOptions(),Reloc::PIC_));M->setDataLayout(TM->createDataLayout());
 PassBuilder PB(TM.get());LoopAnalysisManager L;FunctionAnalysisManager F;CGSCCAnalysisManager G;ModuleAnalysisManager A;PB.registerModuleAnalyses(A);PB.registerCGSCCAnalyses(G);PB.registerFunctionAnalyses(F);PB.registerLoopAnalyses(L);PB.crossRegisterProxies(L,F,G,A);
 PB.buildPerModuleDefaultPipeline(OptimizationLevel::O2).run(*M,A);std::error_code ec;raw_fd_ostream o(v[2],ec);legacy::PassManager P;TM->addPassesToEmitFile(P,o,nullptr,CodeGenFileType::ObjectFile);P.run(*M);}
