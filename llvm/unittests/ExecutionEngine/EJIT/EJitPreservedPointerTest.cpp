//===-- EJitPreservedPointerTest.cpp
//---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "gtest/gtest.h"
#include <array>
#include <sstream>
#if defined(__unix__) && !defined(EJIT_FREESTANDING)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::ejit;

namespace {
enum class RootKind { Array, Pointer, StaticPointer, Absolute, Bound };

struct Probe {
  unsigned Slots;
  RootKind Root;
  bool Bounds;
  bool BigEndian;
  bool Annotated;
  alignas(64) std::array<uint8_t, 6 * 10 * 4> Data{};
  void *Pointer = Data.data();

  Probe(unsigned N, RootKind R, bool B, bool BE, bool A = true)
      : Slots(N), Root(R), Bounds(B), BigEndian(BE), Annotated(A) {
    for (unsigned Cell = 0; Cell != 6; ++Cell)
      for (unsigned Slot = 0; Slot != Slots; ++Slot)
        Data[(Cell * Slots + Slot) * 4 + (BigEndian ? 3 : 0)] = 7 + Cell;
  }

  std::string ir() const {
    std::ostringstream S;
    S << "target datalayout = \"" << (BigEndian ? 'E' : 'e')
      << "-p:64:64-i64:64-n8:16:32:64-S128\"\n"
         "%Row = type { ["
      << Slots << " x i32] }\n";
    if (Root != RootKind::Bound)
      S << "@cfg = external global "
        << (Root == RootKind::Array ? "[6 x %Row]" : "ptr")
        << ", !ejit.metadata !0\n";
    S << "declare void @observe(i8, i16, ptr)\n";
    S << "define i32 @probe(i8 %cell, i16 %slot, ptr %object, i1 %flag) "
         "!ejit.metadata !3 {\nentry:\n"
         "  %cell64 = zext i8 %cell to i64\n";
    S << "  %phase = urem i16 %slot"
      << ", " << Slots << "\n  %s64 = zext i16 %phase to i64\n";
    if (Root == RootKind::Pointer || Root == RootKind::StaticPointer)
      S << "  %root = load ptr, ptr @cfg\n";
    S << "  %p = getelementptr inbounds ";
    if (Root == RootKind::Array)
      S << "[6 x %Row], ptr @cfg, i64 0, i64 %cell64, i32 0, i64 %s64";
    else {
      S << "%Row, ptr ";
      if (Root == RootKind::Pointer || Root == RootKind::StaticPointer)
        S << "%root";
      else if (Root == RootKind::Bound)
        S << "%object";
      else
        S << "inttoptr (i64 " << reinterpret_cast<uintptr_t>(Data.data())
          << " to ptr)";
      S << ", i64 "
        << (Root == RootKind::Bound || Root == RootKind::StaticPointer ? "0"
                                                                        : "%cell64")
        << ", i32 0, i64 %s64";
    }
    S << "\n  %v = load i32, ptr %p, align 4";
    if (Annotated)
      S << ", !" << MD_EJIT_PERIOD_CONST << " !7";
    S << "\n  call void @observe(i8 %cell, i16 %slot, ptr %p)\n"
         "  ret i32 %v\n}\n!0 = !{!1";
    if (Annotated) {
      if (Root == RootKind::Array)
        for (unsigned I = 0; I != Slots; ++I)
          S << ", !" << 20 + I;
      else
        S << ", !8";
    }
    S << "}\n!1 = !{!\"ejit_group_indexed\", !\""
      << (Root == RootKind::StaticPointer ? "static" : "cell") << "\", i32 "
      << (Root == RootKind::Array ? 6 : 0)
      << "}\n"
         "!3 = !{!4, !5, !6";
    if (Root == RootKind::Bound)
      S << ", !9";
    S << "}\n!4 = !{!\"ejit_entry\"}\n"
         "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
         "!6 = !{!\"ejit_free_dim\", !\"\", i32 1}\n!7 = !{}\n"
         "!8 = !{!\"ejit_pointer_layout\", i64 "
      << Slots * 4;
    for (unsigned I = 0; I != Slots; ++I)
      S << ", !" << 40 + I;
    S << "}\n!9 = !{!\"ejit_bound_ptr\", !\"cell\", i32 2, i64 " << Slots * 4;
    if (Annotated)
      for (unsigned I = 0; I != Slots; ++I)
        S << ", !" << 40 + I;
    S << "}\n";
    for (unsigned I = 0; I != Slots; ++I)
      S << '!' << 20 + I << " = !{!\"ejit_period_const_field\", i64 " << I * 4
        << "}\n!" << 40 + I << " = !{i64 " << I * 4 << ", i64 4}\n";
    return S.str();
  }

  bool run(bool Preserve, unsigned Cell, CompileTier Tier,
           ejit::OptimizationLevel Level,
           function_ref<void(Module &, PeriodArrayRegistry &,
                             SpecializationContext &)>
               Adjust = {}) {
    LLVMContext C;
    SMDiagnostic Error;
    auto M = parseAssemblyString(ir(), Error, C);
    if (!M) {
      ADD_FAILURE() << Error.getMessage().str() << '\n' << ir();
      return false;
    }
    PeriodArrayRegistry R;
    if (Root != RootKind::Bound) {
      R.registerArray(Root == RootKind::StaticPointer ? "static" : "cell",
                      "cfg",
                      Root == RootKind::Array ? static_cast<void *>(Data.data())
                                              : static_cast<void *>(&Pointer),
                      Root == RootKind::Array ? 6 : 0);
      if (Bounds && Root != RootKind::Array)
        EXPECT_TRUE(
            R.registerPointerPeriodBounds("cfg", Pointer, 6 * Slots * 4));
    }
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
    Spec.tier = Tier;
    Spec.optLevel = Level;
    if (Root == RootKind::Bound)
      Spec.boundPointers.push_back(
          {Data.data() + Cell * Slots * 4, Slots * 4, 2, Cell});
    if (Adjust)
      Adjust(*M, R, Spec);
    EJitOptimizer Optimizer(R, Preserve);
    Optimizer.runPipeline(*M, Spec);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    unsigned ConstantReturns = 0, Returns = 0;
    bool LiveCell = false, LiveSlot = false;
    for (Instruction &I : instructions(M->getFunction("probe"))) {
      if (const auto *Ret = dyn_cast<ReturnInst>(&I)) {
        ++Returns;
        if (const auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue())) {
          ++ConstantReturns;
          // A static-period root is dimension-independent: the folded value
          // is element 0's, not the tracked cell's.
          EXPECT_EQ(Value->getZExtValue(),
                    Root == RootKind::StaticPointer ? 7u : 7u + Cell);
        }
      }
      if (const auto *Call = dyn_cast<CallBase>(&I))
        if (const auto *Fn = Call->getCalledFunction())
          if (Fn->getName() == "observe") {
            LiveCell |=
                Call->getArgOperand(0) == M->getFunction("probe")->getArg(0);
            LiveSlot |=
                Call->getArgOperand(1) == M->getFunction("probe")->getArg(1);
          }
    }
    EXPECT_EQ(LiveCell, Preserve);
    EXPECT_TRUE(LiveSlot);
    Optimizer.clearAnalyses();
    return Returns && ConstantReturns == Returns;
  }
};
} // namespace

TEST(EJitPreservedPointer, MatchedPipelineMatrix) {
  for (RootKind Root :
       {RootKind::Array, RootKind::Pointer, RootKind::StaticPointer,
        RootKind::Absolute, RootKind::Bound})
    for (bool Bounds : {false, true}) {
      if (Bounds && (Root == RootKind::Array || Root == RootKind::Bound))
        continue;
      for (unsigned Slots : {5u, 10u})
        for (unsigned Cell : {0u, 1u, 5u})
          for (bool BE : {false, true})
            for (CompileTier Tier :
                 {CompileTier::Baseline, CompileTier::Instrumented,
                  CompileTier::PGOUse})
              for (auto Level :
                   {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3}) {
                // A host pointer slot is not a target-endian pointer slot.
                if (BE &&
                    (Root == RootKind::Pointer || Root == RootKind::StaticPointer))
                  continue;
                Probe P(Slots, Root, Bounds, BE);
                SCOPED_TRACE(P.ir());
                EXPECT_TRUE(P.run(false, Cell, Tier, Level));
                EXPECT_TRUE(P.run(true, Cell, Tier, Level));
              }
    }
}

TEST(EJitPreservedPointer, StaticPointerRootBoundariesStayRejected) {
  auto AdjustCase = [](unsigned Case) {
    return [Case](Module &M, PeriodArrayRegistry &R,
                  SpecializationContext &Spec) {
      (void)R;
      (void)Spec;
      Function *F = M.getFunction("probe");
      GlobalVariable *GV = M.getGlobalVariable("cfg");
      MDNode *MD = GV->getMetadata(MD_EJIT_METADATA);
      if (Case == 0) {
        // Drop the layout node: the field-width authorization is missing.
        GV->setMetadata(MD_EJIT_METADATA,
                        MDNode::get(M.getContext(), {MD->getOperand(0).get()}));
      } else if (Case == 1) {
        // Select element 1 of the single static object: aliasing.
        for (Instruction &I : instructions(F))
          if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
            GEP->setOperand(
                1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 1));
            break;
          }
      } else {
        // Rewrite the group node: an untracked real period (Case == 2) or a
        // declared array size that disagrees with the registration.
        MDNode *Group = cast<MDNode>(MD->getOperand(0).get());
        MDString *Period =
            Case == 2
                ? MDString::get(M.getContext(), "other")
                : cast<MDString>(Group->getOperand(1).get());
        Metadata *Size =
            Case == 2
                ? Group->getOperand(2).get()
                : ConstantAsMetadata::get(
                      ConstantInt::get(Type::getInt32Ty(M.getContext()), 4));
        GV->setMetadata(MD_EJIT_METADATA,
                        MDNode::get(M.getContext(),
                                    {MDNode::get(M.getContext(),
                                                 {Group->getOperand(0).get(),
                                                  Period, Size}),
                                     MD->getOperand(1).get()}));
      }
    };
  };
  for (unsigned Case = 0; Case != 4; ++Case) {
    Probe P(5, RootKind::StaticPointer, false, false);
    SCOPED_TRACE(Case);
    SCOPED_TRACE(P.ir());
    EXPECT_FALSE(P.run(true, 1, CompileTier::Baseline,
                       ejit::OptimizationLevel::L2, AdjustCase(Case)));
  }
}

TEST(EJitPreservedPointer, UnmarkedLoadsRemainLive) {
  for (RootKind Root : {RootKind::Array, RootKind::Pointer, RootKind::Bound}) {
    Probe P(5, Root, true, false, false);
    EXPECT_FALSE(
        P.run(false, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
  }
}

TEST(EJitPreservedPointer, RejectionsKeepLoadsAndLiveArguments) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (unsigned Case = 0; Case != 10; ++Case) {
      SCOPED_TRACE(unsigned(Root));
      SCOPED_TRACE(Case);
      Probe P(5, Root, false, false);
      auto Adjust = [&](Module &M, PeriodArrayRegistry &R,
                        SpecializationContext &Spec) {
        Function *F = M.getFunction("probe");
        GlobalVariable *GV = M.getGlobalVariable("cfg");
        if (Case == 0)
          Spec.dimensions.clear();
        else if (Case == 1)
          P.Pointer = nullptr;
        else if (Case == 2)
          ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 20));
        else if (Case == 3) {
          ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 120));
          P.Pointer = P.Data.data() + 4;
        } else if (Case == 4) {
          MDNode *MD = F->getMetadata(MD_EJIT_METADATA);
          F->setMetadata(
              MD_EJIT_METADATA,
              MDNode::get(M.getContext(),
                          {MD->getOperand(0).get(), MD->getOperand(1).get()}));
        } else if (Case == 5) {
          GV->setMetadata(MD_EJIT_METADATA, nullptr);
        } else if (Case == 6 || Case == 7) {
          for (Instruction &I : instructions(F))
            if (auto *LI = dyn_cast<LoadInst>(&I))
              if (LI->getType()->isIntegerTy()) {
                if (Case == 6)
                  LI->setVolatile(true);
                else
                  LI->setAtomic(AtomicOrdering::Monotonic);
              }
        } else {
          auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                           GlobalValue::ExternalLinkage,
                                           nullptr, "cfg_alias");
          Alias->setMetadata(MD_EJIT_METADATA,
                             GV->getMetadata(MD_EJIT_METADATA));
          R.registerArray("cell", "cfg_alias", &P.Pointer, 0);
          if (Case == 9)
            ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 20));
        }
      };
      EXPECT_FALSE(P.run(true, 1, CompileTier::Baseline,
                         ejit::OptimizationLevel::L2, Adjust));
    }
}

TEST(EJitPreservedPointer, VolatileOrAtomicRootCannotAuthorizeAField) {
  for (bool Atomic : {false, true}) {
    Probe P(5, RootKind::Pointer, true, false);
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
              [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *LI = dyn_cast<LoadInst>(&I))
                    if (LI->getType()->isPointerTy()) {
                      if (Atomic) {
                        LI->setAlignment(Align(8));
                        LI->setAtomic(AtomicOrdering::Monotonic);
                      } else
                        LI->setVolatile(true);
                    }
              }));
  }
}

TEST(EJitPreservedPointer, OtherCellAndMalformedRegistrationAreNotRescued) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (bool Bounds : {false, true})
      for (unsigned Case = 0; Case != 5; ++Case) {
        Probe P(5, Root, Bounds, false);
        EXPECT_FALSE(P.run(
            true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
            [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
              if (Case == 0) {
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
                    IRBuilder<> B(GEP);
                    GEP->setOperand(
                        1, B.CreateAdd(GEP->getOperand(1), B.getInt64(1)));
                  }
              } else {
                auto *GV = M.getGlobalVariable("cfg");
                auto *MD = GV->getMetadata(MD_EJIT_METADATA);
                if (Case == 3) {
                  GV->setMetadata(
                      MD_EJIT_METADATA,
                      MDNode::get(
                          M.getContext(),
                          {MD->getOperand(0).get(), MD->getOperand(1).get(),
                           MDNode::get(M.getContext(),
                                       MDString::get(M.getContext(),
                                                     "ejit_group_indexed"))}));
                  return;
                }
                SmallVector<Metadata *, 3> Tag{
                    MDString::get(M.getContext(), "ejit_group_indexed"),
                    MDString::get(M.getContext(), "cell")};
                if (Case == 2)
                  Tag.push_back(MDString::get(M.getContext(), "invalid-size"));
                if (Case == 4)
                  Tag.push_back(ConstantAsMetadata::get(ConstantInt::get(
                      M.getContext(), APInt::getOneBitSet(128, 100))));
                GV->setMetadata(MD_EJIT_METADATA,
                                MDNode::get(M.getContext(),
                                            {MDNode::get(M.getContext(), Tag),
                                             MD->getOperand(1).get()}));
              }
            }));
      }
}

TEST(EJitPreservedPointer, OwnStaleBoundsCannotBorrowAnAliasProof) {
  Probe P(5, RootKind::Pointer, true, false);
  void *AliasPointer = P.Data.data() + 20;
  EXPECT_FALSE(P.run(
      true, 0, CompileTier::Baseline, ejit::OptimizationLevel::L2,
      [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
        auto *GV = M.getGlobalVariable("cfg");
        auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                         GlobalValue::ExternalLinkage, nullptr,
                                         "cfg_alias");
        Alias->setMetadata(MD_EJIT_METADATA, GV->getMetadata(MD_EJIT_METADATA));
        R.registerArray("cell", "cfg_alias", &AliasPointer, 0);
        ASSERT_TRUE(
            R.registerPointerPeriodBounds("cfg_alias", AliasPointer, 100));
        P.Pointer = AliasPointer;
      }));
}

TEST(EJitPreservedPointer, ZeroOffsetFieldRetainsLayoutAuthorization) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute}) {
    Probe P(5, Root, false, false);
    EXPECT_TRUE(P.run(
        true, 0, CompileTier::Baseline, ejit::OptimizationLevel::L2,
        [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
          for (Instruction &I : instructions(M.getFunction("probe")))
            if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
              GEP->setOperand(
                  1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 0));
              GEP->setOperand(
                  3, ConstantInt::get(Type::getInt64Ty(M.getContext()), 0));
            }
        }));
  }
}

TEST(EJitPreservedPointer, OppositeEndianPointerSlotRemainsLive) {
  const uint16_t One = 1;
  bool HostLittle = *reinterpret_cast<const uint8_t *>(&One) != 0;
  Probe P(5, RootKind::Pointer, true, HostLittle);
  EXPECT_FALSE(
      P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
}

TEST(EJitPreservedPointer, NonDefaultAddressSpacePointerSlotRemainsLive) {
  Probe P(5, RootKind::Absolute, true, false);
  EXPECT_FALSE(P.run(
      true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
      [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
        M.setDataLayout(M.getDataLayoutStr() + "-p1:32:32");
        auto *Old = M.getGlobalVariable("cfg");
        auto *GV = new GlobalVariable(M, PointerType::get(M.getContext(), 1),
                                      false, GlobalValue::ExternalLinkage,
                                      nullptr, "new_cfg");
        GV->setMetadata(MD_EJIT_METADATA, Old->getMetadata(MD_EJIT_METADATA));
        GV->takeName(Old);
        Old->replaceAllUsesWith(GV);
        Old->eraseFromParent();
      }));
}

#if defined(__unix__) && !defined(EJIT_FREESTANDING)
TEST(EJitPreservedPointer, StrictAliasRejectsBeforeReadingGuardPage) {
  const long PageSize = sysconf(_SC_PAGESIZE);
  ASSERT_GT(PageSize, 20);
  struct Mapping {
    void *Address;
    size_t Bytes;
    ~Mapping() {
      if (Address != MAP_FAILED)
        munmap(Address, Bytes);
    }
  } Region{mmap(nullptr, 2 * PageSize, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
           size_t(2 * PageSize)};
  ASSERT_NE(Region.Address, MAP_FAILED);
  ASSERT_EQ(mprotect(static_cast<uint8_t *>(Region.Address) + PageSize,
                     PageSize, PROT_NONE),
            0);
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (unsigned AliasStride : {20u, 40u})
      for (const char *Period : {"cell", "other"}) {
        SCOPED_TRACE(static_cast<unsigned>(Root));
        SCOPED_TRACE(AliasStride);
        SCOPED_TRACE(Period);
        Probe P(5, Root, false, false);
        P.Pointer = static_cast<uint8_t *>(Region.Address) + PageSize - 20;
        EXPECT_FALSE(P.run(
            true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
            [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
              auto &C = M.getContext();
              auto *GV = M.getGlobalVariable("cfg");
              auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                               GlobalValue::ExternalLinkage,
                                               nullptr, "cfg_alias");
              auto *MD = GV->getMetadata(MD_EJIT_METADATA);
              auto *Layout = cast<MDNode>(MD->getOperand(1));
              SmallVector<Metadata *, 8> Ops;
              for (const MDOperand &Op : Layout->operands())
                Ops.push_back(Op.get());
              Ops[1] = ConstantAsMetadata::get(
                  ConstantInt::get(Type::getInt64Ty(C), AliasStride));
              auto *Group =
                  MDNode::get(C, {MDString::get(C, "ejit_group_indexed"),
                                  MDString::get(C, Period),
                                  ConstantAsMetadata::get(ConstantInt::get(
                                      Type::getInt32Ty(C), 0))});
              Alias->setMetadata(MD_EJIT_METADATA,
                                 MDNode::get(C, {Group, MDNode::get(C, Ops)}));
              R.registerArray(Period, "cfg_alias", &P.Pointer, 0);
              ASSERT_TRUE(
                  R.registerPointerPeriodBounds("cfg_alias", P.Pointer, 20));
              if (Root == RootKind::Absolute)
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
                    GEP->setOperand(
                        0, ConstantExpr::getIntToPtr(
                               ConstantInt::get(
                                   Type::getInt64Ty(C),
                                   reinterpret_cast<uintptr_t>(P.Pointer)),
                               PointerType::getUnqual(C)));
            }));
      }
}
#endif

TEST(EJitPreservedPointer, DiscoveryCannotOverrideExplicitAliasExtent) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute}) {
    Probe P(5, Root, false, false);
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
              [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
                auto *GV = M.getGlobalVariable("cfg");
                auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                                 GlobalValue::ExternalLinkage,
                                                 nullptr, "cfg_alias");
                Alias->setMetadata(MD_EJIT_METADATA,
                                   GV->getMetadata(MD_EJIT_METADATA));
                R.registerArray("cell", "cfg_alias", &P.Pointer, 0);
                ASSERT_TRUE(
                    R.registerPointerPeriodBounds("cfg_alias", P.Pointer, 20));
                R.setAllocationSizeLookup(
                    {[](const void *Base, void *Context) -> uint64_t {
                       return Base == Context ? 40 : 0;
                     },
                     P.Pointer});
              }));
  }
}

TEST(EJitPreservedPointer, DisjointBoundedRegistrationDoesNotBlockFolding) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (bool Bounds : {false, true}) {
      Probe P(5, Root, Bounds, false);
      std::array<uint32_t, 30> Other{};
      void *OtherPointer = Other.data();
      EXPECT_TRUE(P.run(
          true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
          [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
            auto *GV = M.getGlobalVariable("cfg");
            auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                             GlobalValue::ExternalLinkage,
                                             nullptr, "cfg_other");
            Alias->setMetadata(MD_EJIT_METADATA,
                               GV->getMetadata(MD_EJIT_METADATA));
            R.registerArray("cell", "cfg_other", &OtherPointer, 0);
            ASSERT_TRUE(R.registerPointerPeriodBounds("cfg_other", OtherPointer,
                                                      sizeof(Other)));
          }));
    }
}

#ifndef EJIT_FREESTANDING
namespace {
static uint8_t ObservedCell;
static uint16_t ObservedSlot;
static void *ObservedAddress;
static void observeProbe(uint8_t Cell, uint16_t Slot, void *Address) {
  ObservedCell = Cell;
  ObservedSlot = Slot;
  ObservedAddress = Address;
}
} // namespace

TEST(EJitPreservedPointer, Real64SampleT2Comparison) {
  ASSERT_FALSE(InitializeNativeTarget());
  ASSERT_FALSE(InitializeNativeTargetAsmPrinter());
  for (RootKind Root : {RootKind::Array, RootKind::Pointer, RootKind::Absolute})
    for (unsigned Cell : {0u, 5u})
      for (bool Preserve : {false, true}) {
        Probe P(5, Root, true, false);
        PeriodArrayRegistry R;
        R.registerArray("cell", "cfg",
                        Root == RootKind::Array
                            ? static_cast<void *>(P.Data.data())
                            : static_cast<void *>(&P.Pointer),
                        Root == RootKind::Array ? 6 : 0);
        if (Root != RootKind::Array)
          ASSERT_TRUE(
              R.registerPointerPeriodBounds("cfg", P.Pointer, 6 * 5 * 4));
        auto JOrErr = orc::LLJITBuilder().create();
        ASSERT_TRUE(bool(JOrErr));
        auto J = std::move(*JOrErr);
        if (!J->getTargetTriple().isOSBinFormatELF())
          GTEST_SKIP() << "The raw profile fixture requires an ELF host";
        orc::SymbolMap Symbols;
        Symbols[J->mangleAndIntern("cfg")] = orc::ExecutorSymbolDef(
            orc::ExecutorAddr::fromPtr(Root == RootKind::Array
                                           ? static_cast<void *>(P.Data.data())
                                           : static_cast<void *>(&P.Pointer)),
            JITSymbolFlags::Exported);
        Symbols[J->mangleAndIntern("observe")] =
            orc::ExecutorSymbolDef(orc::ExecutorAddr::fromPtr(&observeProbe),
                                   JITSymbolFlags::Exported);
        cantFail(J->getMainJITDylib().define(
            orc::absoluteSymbols(std::move(Symbols))));
        SpecializationContext Spec;
        Spec.fnName = "probe";
        Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
        Spec.tier = CompileTier::Instrumented;
        Spec.optLevel = ejit::OptimizationLevel::L2;
        EJitOptimizer Optimizer(R, Preserve);
        std::vector<std::string> Names;
        unsigned FinalMarked = 0;
        std::optional<uint64_t> Entries;
        J->getIRTransformLayer().setTransform(
            [&](orc::ThreadSafeModule TSM,
                orc::MaterializationResponsibility &MR)
                -> Expected<orc::ThreadSafeModule> {
              orc::SymbolFlagsMap Flags;
              bool Invalid = false;
              TSM.withModuleDo([&](Module &M) {
                Optimizer.clearAnalyses();
                Optimizer.runPipeline(M, Spec);
                Invalid = verifyModule(M, &errs());
                if (Spec.tier == CompileTier::Instrumented) {
                  Names.assign(Optimizer.getLastCounterNames().begin(),
                               Optimizer.getLastCounterNames().end());
                  for (const std::string &Name : Names) {
                    Flags[J->mangleAndIntern("__profc_" + Name)] =
                        JITSymbolFlags::Exported;
                    Flags[J->mangleAndIntern("__profd_" + Name)] =
                        JITSymbolFlags::Exported;
                  }
                } else {
                  if (auto Count = M.getFunction("probe")->getEntryCount())
                    Entries = Count->getCount();
                  for (Instruction &I : instructions(M.getFunction("probe")))
                    if (auto *LI = dyn_cast<LoadInst>(&I))
                      FinalMarked += LI->hasMetadata(MD_EJIT_PERIOD_CONST);
                }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
                if (!Optimizer.getLastPeriodConstLoadSites().empty())
                  Flags[J->mangleAndIntern("__ejit_period_const_hits")] =
                      JITSymbolFlags::Exported;
#endif
                Optimizer.clearAnalyses();
              });
              if (Invalid)
                return createStringError(inconvertibleErrorCode(),
                                         "invalid parity IR");
              if (!Flags.empty())
                if (auto Err = MR.defineMaterializing(std::move(Flags)))
                  return std::move(Err);
              return std::move(TSM);
            });
        auto makeModule = [&]() {
          auto C = std::make_unique<LLVMContext>();
          SMDiagnostic Error;
          auto M = parseAssemblyString(P.ir(), Error, *C);
          EXPECT_NE(M, nullptr);
          M->setDataLayout(J->getDataLayout());
          M->setTargetTriple(J->getTargetTriple());
          return orc::ThreadSafeModule(std::move(M), std::move(C));
        };
        cantFail(J->addIRModule(makeModule()));
        using Fn = uint32_t (*)(uint8_t, uint16_t, void *, bool);
        Fn T1 = cantFail(J->lookup("probe")).toPtr<Fn>();
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T1(Cell, I, P.Data.data(), I & 1), 7 + Cell);
          EXPECT_EQ(ObservedCell, Cell);
          EXPECT_EQ(ObservedSlot, I);
          EXPECT_EQ(ObservedAddress, P.Data.data() + (Cell * 5 + I % 5) * 4);
        }
        SmallVector<PgoCounterRef, 4> Counters;
        for (const std::string &Name : Names)
          Counters.push_back(
              {Name.c_str(), cantFail(J->lookup("__profc_" + Name)).getValue(),
               cantFail(J->lookup("__profd_" + Name)).getValue()});
        ASSERT_FALSE(Counters.empty());
        Spec.profileData = synthesizeProfileBuffer(Counters);
        ASSERT_FALSE(Spec.profileData.empty());
        Spec.tier = CompileTier::PGOUse;
        auto &JD = cantFail(J->createJITDylib("t2"));
        JD.addToLinkOrder(J->getMainJITDylib());
        cantFail(J->addIRModule(JD, makeModule()));
        Fn T2 = cantFail(J->lookup(JD, "probe")).toPtr<Fn>();
        ASSERT_TRUE(Entries.has_value());
        EXPECT_EQ(*Entries, 64u);
        EXPECT_EQ(FinalMarked, 0u);
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T2(Cell, I, P.Data.data(), I & 1), 7 + Cell);
          EXPECT_EQ(ObservedCell, Cell);
          EXPECT_EQ(ObservedSlot, I);
          EXPECT_EQ(ObservedAddress, P.Data.data() + (Cell * 5 + I % 5) * 4);
        }
      }
}
#endif
