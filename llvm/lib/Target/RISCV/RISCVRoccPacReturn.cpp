
#include "RISCV.h"
#include "RISCVSubtarget.h"
#include "RISCVRegisterInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include <set>

using namespace llvm;

#define DEBUG_TYPE "riscv-rocc-pac-ra"

namespace {
class RoccPacReturnMFPass : public MachineFunctionPass {
private:
  // Track which functions we've already instrumented
  std::set<const MachineFunction*> InstrumentedFunctions;
  
public:
  static char ID;
  
  RoccPacReturnMFPass() : MachineFunctionPass(ID) {}
  
  StringRef getPassName() const override {
    return "RISC-V ROCC PAC Return (MachineFunction)";
  }
  
  bool runOnMachineFunction(MachineFunction &MF) override {
    StringRef Name = MF.getName();
    if (Name.startswith("prince_") ||
        Name.startswith("pac_")) {
      return false;
    }
    // Guard: Check if already processed
    if (InstrumentedFunctions.count(&MF)) {
      errs() << "GUARD: Skipping already instrumented function: " << MF.getName() << "\n";
      return false;
    }
    
    errs() << "========================================\n";
    errs() << "RoccPacReturnMFPass running on: " << MF.getName() << "\n";
    
    const RISCVSubtarget &STI = MF.getSubtarget<RISCVSubtarget>();
    const RISCVInstrInfo *TII = STI.getInstrInfo();
    
    if (!STI.is64Bit())
      return false;
    
    bool Changed = false;
    const unsigned RAReg = RISCV::X1; // ra
    const unsigned SPReg = RISCV::X0; // sp
    
    // --- Check if already instrumented by looking for our instructions ---
    MachineBasicBlock &EntryMBB = MF.front();
    for (auto &MI : EntryMBB) {
      if (MI.getOpcode() == RISCV::ROCC_PRINCE_SIGN) {
        errs() << "WARNING: Function " << MF.getName() 
               << " already has ROCC_PRINCE_SIGN! Skipping.\n";
        errs() << "========================================\n\n";
        return false;
      }
    }
    
    // --- 1) Sign RA IMMEDIATELY AFTER the first SP adjustment ---
    auto InsertPt = EntryMBB.begin();
    bool FoundSPAdjust = false;
    
    while (InsertPt != EntryMBB.end()) {
      // Look for: addi sp, sp, <offset>
      // This includes both regular ADDI and compressed C.ADDI16SP
      if ((InsertPt->getOpcode() == RISCV::ADDI || 
           InsertPt->getOpcode() == RISCV::C_ADDI16SP) &&
          InsertPt->getNumOperands() >= 3 &&
          InsertPt->getOperand(0).isReg() && 
          InsertPt->getOperand(0).getReg() == RISCV::X2 &&
          InsertPt->getOperand(1).isReg() &&
          InsertPt->getOperand(1).getReg() == RISCV::X2) {
        
        // Found SP adjustment! Insert IMMEDIATELY after
        ++InsertPt;
        FoundSPAdjust = true;
        
        errs() << "  Found SP adjustment, inserting SIGN immediately after\n";
        break;
      }
      ++InsertPt;
    }
    
    if (!FoundSPAdjust) {
      // No stack adjustment found - function might be a leaf with no frame
      errs() << "  No SP adjustment found, skipping function\n";
      errs() << "========================================\n\n";
      return false;
    }
    
    DebugLoc DL;
    if (InsertPt != EntryMBB.end())
      DL = InsertPt->getDebugLoc();
    else if (InsertPt != EntryMBB.begin())
      DL = std::prev(InsertPt)->getDebugLoc();
    
    errs() << "Inserting ROCC_PRINCE_SIGN at entry (after SP adjust)\n";
    
    // ra := prince_sign(ra, sp)
    // SP now has its adjusted value
    BuildMI(EntryMBB, InsertPt, DL, TII->get(RISCV::ROCC_PRINCE_SIGN))
        .addReg(RAReg, RegState::Define)
        .addReg(RAReg)
        .addReg(SPReg);
    Changed = true;
    
    // --- 2) Authenticate RA IMMEDIATELY BEFORE SP restoration ---
    int returnCount = 0;
    
    for (auto &MBB : MF) {
      for (auto MI = MBB.begin(), ME = MBB.end(); MI != ME; ++MI) {
        if (!MI->isReturn())
          continue;
        
        returnCount++;
        
        // Walk backwards from return to find the SP restoration
        auto SearchPt = MI;
        bool FoundSPRestore = false;
        
        while (SearchPt != MBB.begin()) {
          --SearchPt;
          
          // Look for: addi sp, sp, <positive offset>
          // This is the epilogue restoring the stack
          if ((SearchPt->getOpcode() == RISCV::ADDI ||
               SearchPt->getOpcode() == RISCV::C_ADDI16SP) &&
              SearchPt->getNumOperands() >= 3 &&
              SearchPt->getOperand(0).isReg() && 
              SearchPt->getOperand(0).getReg() == RISCV::X2 &&
              SearchPt->getOperand(1).isReg() &&
              SearchPt->getOperand(1).getReg() == RISCV::X2) {
            
            // Found SP restoration! Insert BEFORE this instruction
            FoundSPRestore = true;
            
            errs() << "  Found SP restoration before return #" << returnCount 
                   << ", inserting AUTH immediately before\n";
            break;
          }
        }
        
        if (!FoundSPRestore) {
          // No SP restoration found - might be a tail call or unusual epilogue
          errs() << "  WARNING: No SP restoration found for return #" << returnCount 
                 << ", skipping AUTH\n";
          continue;
        }
        
        DebugLoc RDL = SearchPt->getDebugLoc();
        
        errs() << "Inserting ROCC_PRINCE_AUTH before return #" << returnCount 
               << " (before SP restore)\n";
        
        // ra := prince_auth(ra, sp)
        // SP still has its adjusted value (before restoration)
        BuildMI(MBB, SearchPt, RDL, TII->get(RISCV::ROCC_PRINCE_AUTH))
            .addReg(RAReg, RegState::Define)
            .addReg(RAReg)
            .addReg(SPReg);
        Changed = true;
      }
    }
    
    errs() << "Total returns found: " << returnCount << "\n";
    errs() << "========================================\n\n";
    
    // Mark as instrumented
    InstrumentedFunctions.insert(&MF);
    
    return Changed;
  }
};
} // end anonymous namespace

char RoccPacReturnMFPass::ID = 0;

FunctionPass *llvm::createRoccPacReturnMFPass() {
  return new RoccPacReturnMFPass();
}



































// /////data pointer pass. naming is bad
// #include "RISCV.h"
// #include "RISCVSubtarget.h"
// #include "RISCVRegisterInfo.h"
// #include "llvm/CodeGen/MachineFunction.h"
// #include "llvm/CodeGen/MachineFunctionPass.h"
// #include "llvm/CodeGen/MachineInstrBuilder.h"
// #include "llvm/Support/Debug.h"
// #include "llvm/Support/raw_ostream.h"
// #include <set>

// using namespace llvm;

// #define DEBUG_TYPE "riscv-rocc-pac-data-ptr"

// namespace {
// class RoccPacReturnMFPass : public MachineFunctionPass {
// private:
//   // Track which functions we've already instrumented
//   std::set<const MachineFunction*> InstrumentedFunctions;
  
//   // Helper: Check if instruction is a load operation
//   bool isLoadInstr(const MachineInstr &MI) const {
//     unsigned Opc = MI.getOpcode();
//     return Opc == RISCV::LD || Opc == RISCV::LW || Opc == RISCV::LH || 
//            Opc == RISCV::LB || Opc == RISCV::LWU || Opc == RISCV::LHU || 
//            Opc == RISCV::LBU ||
//            // Compressed loads
//            Opc == RISCV::C_LD || Opc == RISCV::C_LW || 
//            Opc == RISCV::C_LDSP || Opc == RISCV::C_LWSP;
//   }
  
//   // Helper: Check if instruction is a store operation
//   bool isStoreInstr(const MachineInstr &MI) const {
//     unsigned Opc = MI.getOpcode();
//     return Opc == RISCV::SD || Opc == RISCV::SW || Opc == RISCV::SH || 
//            Opc == RISCV::SB ||
//            // Compressed stores
//            Opc == RISCV::C_SD || Opc == RISCV::C_SW ||
//            Opc == RISCV::C_SDSP || Opc == RISCV::C_SWSP;
//   }
  
//   // Helper: Check if this is a pointer load (loading a pointer value, not dereferencing)
//   // We want to protect: current = ptr->next (loading a pointer)
//   // We DON'T want to protect: val = ptr->data (loading an integer)
//   bool isPointerLoad(const MachineInstr &MI) const {
//     if (!isLoadInstr(MI))
//       return false;
    
//     // Only protect loads where we're loading a POINTER value
//     // Heuristic: If the loaded value is used as a base for another load/store,
//     // it's likely a pointer. For simplicity, we'll protect ALL loads from
//     // non-stack memory and let the user refine based on results.
//     // 
//     // Better approach: Only protect loads where offset is 8 (loading 'next' field)
//     // since in our test, pointers are at offset 8 in the Node structure
    
//     if (MI.getNumOperands() >= 3 && MI.getOperand(2).isImm()) {
//       int64_t Offset = MI.getOperand(2).getImm();
//       // Offset 8 is typically the 'next' pointer field in our Node struct
//       // Offset 0 is the 'data' field
//       if (Offset == 8) {
//         return true;  // This is loading a pointer field
//       }
//     }
    
//     return false;
//   }
  
//   // Helper: Check if this is a pointer store (storing a pointer value)
//   bool isPointerStore(const MachineInstr &MI) const {
//     if (!isStoreInstr(MI))
//       return false;
    
//     // Only protect stores where we're storing a POINTER value
//     // Same heuristic: offset 8 is the 'next' field
//     if (MI.getNumOperands() >= 3 && MI.getOperand(2).isImm()) {
//       int64_t Offset = MI.getOperand(2).getImm();
//       if (Offset == 8) {
//         return true;  // This is storing to a pointer field
//       }
//     }
    
//     return false;
//   }
  
//   // Helper: Get base register from load/store instruction
//   // Returns 0 if not applicable or if it's SP (we skip SP-based accesses)
//   unsigned getBaseRegister(const MachineInstr &MI) const {
//     // Format: LD rd, offset(rs1) -> operands: rd, rs1, offset
//     // Format: SD rs2, offset(rs1) -> operands: rs2, rs1, offset
    
//     if (isLoadInstr(MI)) {
//       if (MI.getNumOperands() >= 2 && MI.getOperand(1).isReg()) {
//         unsigned BaseReg = MI.getOperand(1).getReg();
//         // Skip stack pointer accesses - these are typically safe
//         if (BaseReg == RISCV::X2) // SP
//           return 0;
//         return BaseReg;
//       }
//     } else if (isStoreInstr(MI)) {
//       if (MI.getNumOperands() >= 2 && MI.getOperand(1).isReg()) {
//         unsigned BaseReg = MI.getOperand(1).getReg();
//         // Skip stack pointer accesses
//         if (BaseReg == RISCV::X2) // SP
//           return 0;
//         return BaseReg;
//       }
//     }
//     return 0;
//   }
  
// public:
//   static char ID;
  
//   RoccPacReturnMFPass() : MachineFunctionPass(ID) {}
  
//   StringRef getPassName() const override {
//     return "RISC-V ROCC PAC Data Pointer Protection";
//   }
  
//   bool runOnMachineFunction(MachineFunction &MF) override {
//     // Guard: Check if already processed
//     if (InstrumentedFunctions.count(&MF)) {
//       errs() << "GUARD: Skipping already instrumented function: " << MF.getName() << "\n";
//       return false;
//     }
    
//     errs() << "========================================\n";
//     errs() << "RoccPacDataPointerPass running on: " << MF.getName() << "\n";
    
//     const RISCVSubtarget &STI = MF.getSubtarget<RISCVSubtarget>();
//     const RISCVInstrInfo *TII = STI.getInstrInfo();
    
//     if (!STI.is64Bit()) {
//       errs() << "  Skipping: Not 64-bit RISC-V\n";
//       errs() << "========================================\n\n";
//       return false;
//     }
    
//     bool Changed = false;
//     const unsigned ContextReg = RISCV::X0; // Use zero register as constant context
//                                             // This ensures same context across all functions
    
//     int loadCount = 0;
//     int storeCount = 0;
//     int authenticatedLoads = 0;
//     int signedStores = 0;
    
//     // Iterate through all basic blocks
//     for (auto &MBB : MF) {
//       // We need to be careful with iterator invalidation
//       // Collect instructions to instrument first, then instrument them
//       SmallVector<MachineInstr*, 16> LoadsToAuth;
//       SmallVector<MachineInstr*, 16> StoresToSign;
      
//       for (auto &MI : MBB) {
//         if (isPointerLoad(MI)) {  // Only pointer loads, not data loads!
//           loadCount++;
//           unsigned BaseReg = getBaseRegister(MI);
//           if (BaseReg != 0) {
//             LoadsToAuth.push_back(&MI);
//           }
//         } else if (isPointerStore(MI)) {  // Only pointer stores, not data stores!
//           storeCount++;
//           unsigned BaseReg = getBaseRegister(MI);
//           if (BaseReg != 0) {
//             StoresToSign.push_back(&MI);
//           }
//         }
//       }
      
//       // Now instrument the loads (authenticate pointer AFTER loading it)
//       for (auto *MI : LoadsToAuth) {
//         unsigned BaseReg = getBaseRegister(*MI);
//         if (BaseReg == 0) continue;
        
//         // Get the destination register (where the pointer is loaded into)
//         if (!MI->getOperand(0).isReg()) continue;
//         unsigned DestReg = MI->getOperand(0).getReg();
        
//         DebugLoc DL = MI->getDebugLoc();
        
//         errs() << "  Loading pointer into reg " << DestReg 
//                << " from base reg " << BaseReg << " at " << *MI;
        
//         // Insert authentication AFTER the load
//         // The loaded value is encrypted, we need to decrypt it
//         auto InsertPt = std::next(MachineBasicBlock::iterator(MI));
        
//         errs() << "  Authenticating loaded pointer value (reg " << DestReg << ")\n";
        
//         // loaded_ptr := prince_auth(loaded_ptr, zero)
//         // This decrypts the loaded pointer value
//         BuildMI(MBB, InsertPt, DL, TII->get(RISCV::ROCC_PRINCE_AUTH))
//             .addReg(DestReg, RegState::Define)
//             .addReg(DestReg)
//             .addReg(ContextReg);
        
//         authenticatedLoads++;
//         Changed = true;
//       }
      
//       // Now instrument the stores (sign pointer value before storing)
//       for (auto *MI : StoresToSign) {
//         unsigned BaseReg = getBaseRegister(*MI);
//         if (BaseReg == 0) continue;
        
//         // Get the source register (the pointer value being stored)
//         if (!MI->getOperand(0).isReg()) continue;
//         unsigned SrcReg = MI->getOperand(0).getReg();
        
//         DebugLoc DL = MI->getDebugLoc();
        
//         errs() << "  Storing pointer from reg " << SrcReg
//                << " to base reg " << BaseReg << " at " << *MI;
        
//         errs() << "  Signing pointer value (reg " << SrcReg << ") before STORE\n";
        
//         // Insert signing BEFORE the store
//         // ptr_to_store := prince_sign(ptr_to_store, zero)
//         // This encrypts the pointer value before storing
//         BuildMI(MBB, MI, DL, TII->get(RISCV::ROCC_PRINCE_SIGN))
//             .addReg(SrcReg, RegState::Define)
//             .addReg(SrcReg)
//             .addReg(ContextReg);
        
//         signedStores++;
//         Changed = true;
//       }
//     }
    
//     errs() << "Statistics:\n";
//     errs() << "  Total loads found: " << loadCount << "\n";
//     errs() << "  Total stores found: " << storeCount << "\n";
//     errs() << "  Loads authenticated: " << authenticatedLoads << "\n";
//     errs() << "  Stores signed: " << signedStores << "\n";
//     errs() << "========================================\n\n";
    
//     // Mark as instrumented
//     if (Changed) {
//       InstrumentedFunctions.insert(&MF);
//     }
    
//     return Changed;
//   }
// };
// } // end anonymous namespace

// char RoccPacReturnMFPass::ID = 0;

// FunctionPass *llvm::createRoccPacReturnMFPass() {
//   return new RoccPacReturnMFPass();
// }