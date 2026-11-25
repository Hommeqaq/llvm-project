//===-- EJitStructFieldPass.h - JIT Constant Substitution Pass ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H

#include "llvm/ExecutionEngine/EJIT/EJitFieldFoldSupport.h"

struct EJitWorkerVerifyCapture;

/// PASS6: JIT-time specialization pass. Scans the module for load instructions
/// with !ejit.period_const metadata, reads the actual runtime values from process
/// memory via the PeriodArrayRegistry or a borrowed bound-pointer view, and
/// replaces the loads with LLVM constants.
class EJitStructFieldPass : public EJitFieldFoldSupport,
                            public PassInfoMixin<EJitStructFieldPass> {
public:
  using EJitFieldFoldSupport::EJitFieldFoldSupport;
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

#ifdef EJIT_WORKER_VERIFY_SUBSTITUTION
  void setWorkerVerifyCapture(EJitWorkerVerifyCapture *Capture) {
    workerVerify_ = Capture;
  }
#endif

private:
#ifdef EJIT_WORKER_VERIFY_SUBSTITUTION
  EJitWorkerVerifyCapture *workerVerify_ = nullptr;
#endif
};
} // namespace llvm::ejit

#endif
