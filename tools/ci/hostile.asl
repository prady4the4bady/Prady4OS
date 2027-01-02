// DDR-1244 section 11: what a hostile or broken table may ask for. tools/ci/hostile.hex is this, compiled:
// iasl, then tools/ci/battcheck.py hex <aml> tools/ci/hostile.hex
DefinitionBlock ("hostile.aml", "DSDT", 2, "PRADY", "HOSTILE", 1)
{
    Name (BUF0, Buffer (64) { 1, 2, 3 })
    Scope (\_SB)
    {
        Device (PCI0)
        {
            Name (_HID, "PNP0A03")
            Device (DEV0)           // its address is asked for at each access, and the method replaces BUF0
            {
                Method (_ADR) { CopyObject (Buffer (4) { 9, 9, 9, 9 }, \BUF0) Return (0x10000) }
                OperationRegion (CFG, PCI_Config, 0, 0x40)
                Field (CFG, ByteAcc, NoLock, Preserve) { F0, 8 }
                OperationRegion (END, PCI_Config, 0xFFFFFFFFFFFFFFFC, 0x40)
                Field (END, DWordAcc, NoLock, Preserve) { E0, 32 }
            }
        }
    }
    Method (UAF) { Store (RefOf (\_SB.PCI0.DEV0.F0), BUF0) Return (1) }
    Method (WRAP) { Return (\_SB.PCI0.DEV0.E0) }

    // one access to D9 is 8 to D8, each of them 8 to D7, ...
    OperationRegion (IO0, SystemIO, 0x500, 16)
    Field (IO0, ByteAcc, NoLock, Preserve) { I0, 8, D0, 8 }
    IndexField (I0, D0, ByteAcc, NoLock, Preserve) { D1, 64 }
    IndexField (I0, D1, ByteAcc, NoLock, Preserve) { D2, 64 }
    IndexField (I0, D2, ByteAcc, NoLock, Preserve) { D3, 64 }
    IndexField (I0, D3, ByteAcc, NoLock, Preserve) { D4, 64 }
    IndexField (I0, D4, ByteAcc, NoLock, Preserve) { D5, 64 }
    IndexField (I0, D5, ByteAcc, NoLock, Preserve) { D6, 64 }
    IndexField (I0, D6, ByteAcc, NoLock, Preserve) { D7, 64 }
    IndexField (I0, D7, ByteAcc, NoLock, Preserve) { D8, 64 }
    IndexField (I0, D8, ByteAcc, NoLock, Preserve) { D9, 64 }
    Method (NEST) { Return (D9) }
}
