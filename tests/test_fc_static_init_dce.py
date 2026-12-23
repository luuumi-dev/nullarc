"""Regressions for LLVM function-constant + air.static_init DCE in NVMTLLibraryLoad.m."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
LIBLOAD = ROOT / "src/nmplugin/NVMTLLibraryLoad.m"


class FcStaticInitDceTest(unittest.TestCase):
    def test_fc_dce_helpers_and_safety_invariants(self):
        src = LIBLOAD.read_text()
        # Must gate behind env var escape hatch and only activate on large static_init modules.
        self.assertIn('getenv("NVMTL_NO_FC_DCE")', src)
        self.assertIn('strstr(utf8, "air.static_init")', src)
        # Must require single static_init constructor and clone before simulating.
        self.assertIn("if (nctors != 1 || !modCtor)", src)
        self.assertIn("gFcDce.CloneModule(mod)", src)
        # Must accept both zeroinitializer (IsNull) and undef (IsUndef) internal/private globals.
        self.assertIn("(lk == 8 || lk == 9)", src)
        self.assertIn("(gFcDce.IsNull(init) || gFcDce.IsUndef(init))", src)
        # Must verify constant address space (2) and zero stores outside modCtor.
        self.assertIn("GetPointerAddressSpace(gFcDce.TypeOf(gv)) != 2", src)
        self.assertIn("nvmtl_fc_global_readonly_outside(imgs[gi].modGv, modCtor)", src)
        # Must require simCtor to collapse to a single basic block on final verification pass.
        self.assertIn("if (!onlyBB || gFcDce.GetNextBasicBlock(onlyBB))", src)
        # Must NEVER modify modCtor so reflection bindings and varyings remain identical.
        self.assertIn("if (!bb || gFcDce.GetBasicBlockParent(bb) == modCtor) continue;", src)
        self.assertIn("if (!gFcDce.IsDeclaration(fn) && fn != modCtor)", src)
        # Must inline remaining live internal helpers (e.g. apply_color_opcode) before translation.
        self.assertIn('nvLLVMRunPasses(mod, "cgscc(inline)", NULL, pbo)', src)
        # Must fall back transparently to original unmodified IR if translator refuses pruned IR.
        self.assertIn("fc dce: translator refused pruned IR", src)
        self.assertIn("xlate_fc(ll.UTF8String, stage.UTF8String", src)
        # Must separate DCE'd cache entries (fc2) from legacy bloated fc1 entries.
        self.assertIn('getenv("NVMTL_NO_FC_DCE") ? @"fc1" : @"fc2"', src)
        # Must also optimize sampler specialization paths when function constants are present.
        self.assertEqual(src.count("nvmtl_fc_dce_air_for_dict(fn->_air, fn->_fc)"), 2)


if __name__ == "__main__":
    unittest.main()
