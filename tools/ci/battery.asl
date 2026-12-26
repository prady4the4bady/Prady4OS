/* tools/ci/battery.asl -- DDR-1244: the table that smoke-battery adds to QEMU's.
 * After a change: iasl -oa -of battery.asl, battcheck.py hex battery.aml, battcheck.py
 * ref (needs acpiexec).
 *   T000 to T048  calculations; battery.ref has Intel's results for them
 *   SELF          the same results, compared by the interpreter itself
 *   BTEC          an embedded controller at a serial port, behind which the gate is
 *   BAT0 to BAT2  batteries: from the controller; from constants; the self-check */
DefinitionBlock ("", "SSDT", 2, "PRADY", "BATTERY", 1)
{
    External (NOPE, IntObj)
    Name (INT1, 0x1234)
    Name (STR1, "ab12")
    Name (STR2, "x")
    Name (BUF1, Buffer (8) { 1, 2, 3, 4, 5, 6, 7, 8 })
    Name (PKG1, Package () { 1, "two", Buffer () { 3 }, Package () { 4, 5 }, INT1 })
    Alias (INT1, ALI1)
    Mutex (MTX, 0)
    Event (EVT)
    OperationRegion (RAMR, SystemMemory, 0xBF000, 0x100)
    Field (RAMR, ByteAcc, NoLock, Preserve) { FA, 3, FB, 7, FC, 14, , 8, FD, 40, FE, 100 }
    Field (RAMR, DWordAcc, NoLock, WriteAsOnes) { Offset (0x40), GA, 5, GB, 27, GC, 33 }
    Field (RAMR, ByteAcc, NoLock, WriteAsZeros) { Offset (0x50), WA, 4, WB, 4 }
    Field (RAMR, ByteAcc, NoLock, Preserve) { Offset (0x60), IDX, 8, DAT, 8, BNK, 8 }
    IndexField (IDX, DAT, ByteAcc, NoLock, Preserve) { Offset (5), IFA, 8, IFB, 8 }
    BankField (RAMR, BNK, 3, ByteAcc, NoLock, Preserve) { Offset (0x70), BKA, 8 }
    Method (FACT, 1) { If (Arg0 <= 1) { Return (1) } Return (Arg0 * FACT (Arg0 - 1)) }
    Method (SETR, 1) { Arg0 = 77 }
    Method (SETB, 1) { Arg0 [1] = 0xEE }
    Method (LOCN, 0) { Name (LOC1, 5) LOC1 += 2 Return (LOC1) }
    Method (FORI, 1) { }
    Scope (\_SB) {
        Device (DEVA) {
            Name (_HID, EisaId ("PRY0001"))
            Name (VALA, 1)
            Method (GETA, 0) { Return (VALA) }
            Device (DEVB) { Name (_HID, "PRDY0002") Method (GETB, 0) { Return (VALA + ^^VALA) } }
        }
    }
    Method (T000, 0, Serialized) {
        Local7 = Package (15) { }
        Local7 [0] = 5 + 3
        Local7 [1] = 5 - 3
        Local7 [2] = 3 - 5
        Local7 [3] = 7 * 6
        Local7 [4] = 100 / 7
        Local7 [5] = 100 % 7
        Local7 [6] = 1 << 40
        Local7 [7] = 0xFF00 >> 4
        Local7 [8] = 6 & 3
        Local7 [9] = 6 | 3
        Local7 [10] = 6 ^ 3
        Local7 [11] = ~0
        Local7 [12] = NAnd (6, 3)
        Local7 [13] = NOr (6, 3)
        Local7 [14] = Not (5)
        Return (Local7)
    }
    Method (T001, 0, Serialized) {
        Divide (100, 7, Local0, Local1)
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Return (Local7)
    }
    Method (T002, 0, Serialized) {
        Local0 = 5
        Local0++
        Local0++
        Local0--
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T003, 0, Serialized) {
        Local7 = Package (6) { }
        Local7 [0] = FindSetLeftBit (0x50)
        Local7 [1] = FindSetRightBit (0x50)
        Local7 [2] = FindSetLeftBit (0)
        Local7 [3] = FindSetRightBit (0)
        Local7 [4] = FromBCD (0x1234)
        Local7 [5] = ToBCD (1234)
        Return (Local7)
    }
    Method (T004, 0, Serialized) {
        Local7 = Package (9) { }
        Local7 [0] = 1 == 1
        Local7 [1] = 1 != 1
        Local7 [2] = 1 < 2
        Local7 [3] = 2 <= 1
        Local7 [4] = 3 > 2
        Local7 [5] = 2 >= 3
        Local7 [6] = 1 && 0
        Local7 [7] = 1 || 0
        Local7 [8] = !5
        Return (Local7)
    }
    Method (T005, 0, Serialized) {
        Local7 = Package (5) { }
        Local7 [0] = "abc" == "abc"
        Local7 [1] = "abc" < "abd"
        Local7 [2] = "abc" > "ab"
        Local7 [3] = Buffer () { 1, 2 } == Buffer () { 1, 2 }
        Local7 [4] = Buffer () { 1, 3 } > Buffer () { 1, 2, 9 }
        Return (Local7)
    }
    Method (T006, 0, Serialized) {
        Local1 = 0
        Local0 = 0
        While (Local0 < 10) { Local0++; If (Local0 == 3) { Continue } If (Local0 == 8) { Break } Local1 += Local0 }
        Local7 = Package (2) { }
        Local7 [0] = Local1
        Local7 [1] = Local0
        Return (Local7)
    }
    Method (T007, 0, Serialized) {
        Local7 = Package (1) { }
        Local7 [0] = FACT (10)
        Return (Local7)
    }
    Method (T008, 0, Serialized) {
        FA = 5
        FB = 0x55
        FC = 0x2ABC
        FD = 0x1122334455
        Local7 = Package (4) { }
        Local7 [0] = FA
        Local7 [1] = FB
        Local7 [2] = FC
        Local7 [3] = FD
        Return (Local7)
    }
    Method (T009, 0, Serialized) {
        FE = Buffer () { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0xFF }
        Local7 = Package (1) { }
        Local7 [0] = FE
        Return (Local7)
    }
    Method (T010, 0, Serialized) {
        GA = 0x15
        GB = 0x7654321
        GC = 0x1AAAAAAAA
        Local7 = Package (3) { }
        Local7 [0] = GA
        Local7 [1] = GB
        Local7 [2] = GC
        Return (Local7)
    }
    Method (T011, 0, Serialized) {
        WA = 0xF
        WB = 0xA
        Local7 = Package (2) { }
        Local7 [0] = WA
        Local7 [1] = WB
        Return (Local7)
    }
    Method (T012, 0, Serialized) {
        IFA = 0x42
        Local0 = IDX
        Local1 = DAT
        IFB = 0x43
        Local7 = Package (5) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Local7 [2] = IDX
        Local7 [3] = DAT
        Local7 [4] = IFA
        Return (Local7)
    }
    Method (T013, 0, Serialized) {
        BKA = 0x99
        Local7 = Package (2) { }
        Local7 [0] = BKA
        Local7 [1] = BNK
        Return (Local7)
    }
    Method (T014, 0, Serialized) {
        Local7 = Package (8) { }
        Local7 [0] = Concatenate ("a", "b")
        Local7 [1] = Concatenate ("x", 0x1F)
        Local7 [2] = Concatenate (1, 2)
        Local7 [3] = Concatenate (Buffer () { 1 }, Buffer () { 2, 3 })
        Local7 [4] = Concatenate ("q", Buffer () { 1, 2 })
        Local7 [5] = Concatenate (5, "1F")
        Local7 [6] = Concatenate (Buffer () { 9 }, "ab")
        Local7 [7] = Concatenate (Buffer () { 9 }, 3)
        Return (Local7)
    }
    Method (T015, 0, Serialized) {
        Local7 = Package (12) { }
        Local7 [0] = ToHexString (0x1F)
        Local7 [1] = ToDecimalString (1234)
        Local7 [2] = ToHexString (Buffer () { 1, 0xAB })
        Local7 [3] = ToDecimalString (Buffer () { 1, 200 })
        Local7 [4] = ToInteger ("0x1F")
        Local7 [5] = ToInteger ("123")
        Local7 [6] = ToInteger (Buffer () { 1, 2 })
        Local7 [7] = ToBuffer (0x1234)
        Local7 [8] = ToBuffer ("ab")
        Local7 [9] = ToString (Buffer () { 0x41, 0x42, 0, 0x43 })
        Local7 [10] = ToString (Buffer () { 0x41, 0x42, 0x43 }, 2)
        Local7 [11] = ToHexString ("ab")
        Return (Local7)
    }
    Method (T016, 0, Serialized) {
        Local7 = Package (3) { }
        Local7 [0] = Mid ("abcdef", 2, 3)
        Local7 [1] = Mid (Buffer () { 1, 2, 3, 4 }, 1, 2)
        Local7 [2] = Mid ("abc", 1, 99)
        Return (Local7)
    }
    Method (T017, 0, Serialized) {
        Local0 = Package () { 1, 2, 3 }
        Local1 = Local0
        Local1 [1] = 9
        Local7 = Package (3) { }
        Local7 [0] = DerefOf (Local0 [1])
        Local7 [1] = DerefOf (Local1 [1])
        Local7 [2] = SizeOf (Local0)
        Return (Local7)
    }
    Method (T018, 0, Serialized) {
        Local0 = Buffer () { 1, 2, 3 }
        SETB (Local0)
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T019, 0, Serialized) {
        Local0 = 5
        SETR (RefOf (Local0))
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T020, 0, Serialized) {
        SETR (RefOf (INT1))
        Local0 = INT1
        INT1 = 0x1234
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T021, 0, Serialized) {
        STR1 = 0x55
        Local0 = STR1
        STR1 = "ab12"
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = STR1
        Return (Local7)
    }
    Method (T022, 0, Serialized) {
        INT1 = "1F"
        Local0 = INT1
        INT1 = 0x1234
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T023, 0, Serialized) {
        BUF1 = 0x1122
        Local0 = BUF1
        BUF1 = Buffer () { 1, 2, 3, 4, 5, 6, 7, 8 }
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = BUF1
        Return (Local7)
    }
    Method (T024, 0, Serialized) {
        Local7 = Package (11) { }
        Local7 [0] = ObjectType (INT1)
        Local7 [1] = ObjectType (STR1)
        Local7 [2] = ObjectType (BUF1)
        Local7 [3] = ObjectType (PKG1)
        Local7 [4] = ObjectType (FA)
        Local7 [5] = ObjectType (RAMR)
        Local7 [6] = ObjectType (FACT)
        Local7 [7] = ObjectType (\_SB)
        Local7 [8] = ObjectType (MTX)
        Local7 [9] = ObjectType (EVT)
        Local7 [10] = ObjectType (Local0)
        Return (Local7)
    }
    Method (T025, 0, Serialized) {
        Local7 = Package (6) { }
        Local7 [0] = SizeOf (STR1)
        Local7 [1] = SizeOf (BUF1)
        Local7 [2] = SizeOf (PKG1)
        Local7 [3] = CondRefOf (NOPE)
        Local7 [4] = CondRefOf (INT1, Local0)
        Local7 [5] = DerefOf (Local0)
        Return (Local7)
    }
    Method (T026, 0, Serialized) {
        Local0 = Package () { 1, 3, 5, 7, 5 }
        Local7 = Package (5) { }
        Local7 [0] = Match (Local0, MGT, 3, MTR, 0, 0)
        Local7 [1] = Match (Local0, MEQ, 9, MTR, 0, 0)
        Local7 [2] = Match (Local0, MEQ, 5, MTR, 0, 3)
        Local7 [3] = Match (Local0, MLE, 6, MGE, 4, 0)
        Local7 [4] = Match (Local0, MLT, 6, MGT, 4, 0)
        Return (Local7)
    }
    Method (T027, 0, Serialized) {
        CreateDWordField (BUF1, 2, DW)
        CreateField (BUF1, 4, 12, BF)
        CreateBitField (BUF1, 9, BT)
        Local0 = DW
        Local1 = BF
        Local2 = BT
        DW = 0xAABBCCDD
        BF = 0x123
        Local3 = BUF1
        BUF1 = Buffer () { 1, 2, 3, 4, 5, 6, 7, 8 }
        Local7 = Package (4) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Local7 [2] = Local2
        Local7 [3] = Local3
        Return (Local7)
    }
    Method (T028, 0, Serialized) {
        Name (LOC1, 5)
        LOC1 += 2
        Local7 = Package (1) { }
        Local7 [0] = LOC1
        Return (Local7)
    }
    Method (T029, 0, Serialized) {
        Local7 = Package (1) { }
        Local7 [0] = LOCN () + LOCN ()
        Return (Local7)
    }
    Method (T030, 0, Serialized) {
        Local0 = 0
        Switch (ToInteger (INT1)) { Case (1) { Local0 = 1 } Case (0x1234) { Local0 = 2 } Default { Local0 = 3 } }
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T031, 0, Serialized) {
        Local7 = Package (3) { }
        Local7 [0] = "12" + 1
        Local7 [1] = 1 + "0x12"
        Local7 [2] = Buffer () { 5 } + 1
        Return (Local7)
    }
    Method (T032, 0, Serialized) {
        Local7 = Package (3) { }
        Local7 [0] = _OSI ("Windows 2015")
        Local7 [1] = _OSI ("Linux")
        Local7 [2] = _REV
        Return (Local7)
    }
    Method (T033, 0, Serialized) {
        Local7 = Package (1) { }
        Local7 [0] = PKG1
        Return (Local7)
    }
    Method (T034, 0, Serialized) {
        Local0 = PKG1
        Local1 = DerefOf (Local0 [3])
        Local1 [0] = 99
        Local7 = Package (2) { }
        Local7 [0] = DerefOf (DerefOf (PKG1 [3]) [0])
        Local7 [1] = DerefOf (Local1 [0])
        Return (Local7)
    }
    Method (T035, 0, Serialized) {
        Local0 = RefOf (INT1)
        DerefOf (Local0) = 6
        Local1 = INT1
        INT1 = 0x1234
        Local7 = Package (1) { }
        Local7 [0] = Local1
        Return (Local7)
    }
    Method (T036, 0, Serialized) {
        Local0 = ConcatenateResTemplate (ResourceTemplate () { IO (Decode16, 1, 1, 1, 1) }, ResourceTemplate () { IRQNoFlags () { 3 } })
        Local0 [SizeOf (Local0) - 1] = 0
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Method (T037, 0, Serialized) {
        CopyObject ("text", Local0)
        Local1 = "abc"
        Local1 [1] = 0x58
        Local7 = Package (3) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Local7 [2] = STR1
        Return (Local7)
    }
    Method (T038, 0, Serialized) {
        Local0 = Acquire (MTX, 100)
        Local1 = Acquire (MTX, 100)
        Release (MTX)
        Release (MTX)
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Return (Local7)
    }
    Method (T039, 0, Serialized) {
        Local0 = 0
        Local1 = 1
        If (Local0) { Local2 = 1 } ElseIf (Local1) { If (Local0) { Local2 = 2 } Else { Local2 = 3 } }
        Local7 = Package (1) { }
        Local7 [0] = Local2
        Return (Local7)
    }
    Method (T040, 0, Serialized) {
        Signal (EVT)
        Local0 = Wait (EVT, 10)
        Local1 = Wait (EVT, 10)
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = Local1
        Return (Local7)
    }
    Method (T041, 0, Serialized) {
        Local0 = Package () { 1, 2 }
        Local1 = RefOf (Local0)
        DerefOf (Local1) [0] = 7
        Local7 = Package (3) { }
        Local7 [0] = DerefOf (Local0 [0])
        Local7 [1] = SizeOf (Local1)
        Local7 [2] = ObjectType (Local1)
        Return (Local7)
    }
    Method (T042, 0, Serialized) {
        Local0 = 1
        Local1 = 200
        Local2 = Local0 << Local1
        Local3 = 0xF0 >> 64
        Local7 = Package (2) { }
        Local7 [0] = Local2
        Local7 [1] = Local3
        Return (Local7)
    }
    Method (T043, 0, Serialized) {
        ALI1 = 0x77
        Local0 = INT1
        INT1 = 0x1234
        Local7 = Package (2) { }
        Local7 [0] = Local0
        Local7 [1] = ALI1
        Return (Local7)
    }
    Method (T044, 0, Serialized) {
        \_SB.DEVA.VALA = 5
        Local7 = Package (2) { }
        Local7 [0] = \_SB.DEVA.GETA ()
        Local7 [1] = \_SB.DEVA.DEVB.GETB ()
        Return (Local7)
    }
    Method (T045, 0, Serialized) {
        FE = 0x55
        Local7 = Package (1) { }
        Local7 [0] = FE
        Return (Local7)
    }
    Method (T046, 0, Serialized) {
        STR2 = "0123456789"
        STR2 = Buffer () { 1, 2, 0x1F }
        Local7 = Package (1) { }
        Local7 [0] = STR2
        Return (Local7)
    }
    Method (T047, 0, Serialized) {
        Local0 = Package (3) { 1 }
        Local7 = Package (3) { }
        Local7 [0] = SizeOf (Local0)
        Local7 [1] = ObjectType (Local0 [2])
        Local7 [2] = ObjectType (Local0 [0])
        Return (Local7)
    }
    Method (T048, 0, Serialized) {
        Local0 = 0
        Local1 = Package () { 4, 5, 6 }
        FORI (Local1)
        Local7 = Package (1) { }
        Local7 [0] = Local0
        Return (Local7)
    }
    Name (GOOD, 0)
    Name (BADN, 0)
    Method (CHEK, 2) { If (Arg0 == Arg1) { GOOD++ } Else { BADN++ } }
    Method (SELF, 0, Serialized)
    {
        GOOD = 0
        BADN = 0
        Local0 = T000 ()
        CHEK (DerefOf (Local0 [0]), 0x8)
        CHEK (DerefOf (Local0 [1]), 0x2)
        CHEK (DerefOf (Local0 [2]), 0xFFFFFFFE)
        CHEK (DerefOf (Local0 [3]), 0x2A)
        CHEK (DerefOf (Local0 [4]), 0xE)
        CHEK (DerefOf (Local0 [5]), 0x2)
        CHEK (DerefOf (Local0 [6]), 0x0)
        CHEK (DerefOf (Local0 [7]), 0xFF0)
        CHEK (DerefOf (Local0 [8]), 0x2)
        CHEK (DerefOf (Local0 [9]), 0x7)
        CHEK (DerefOf (Local0 [10]), 0x5)
        CHEK (DerefOf (Local0 [11]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [12]), 0xFFFFFFFD)
        CHEK (DerefOf (Local0 [13]), 0xFFFFFFF8)
        CHEK (DerefOf (Local0 [14]), 0xFFFFFFFA)
        Local0 = T001 ()
        CHEK (DerefOf (Local0 [0]), 0x2)
        CHEK (DerefOf (Local0 [1]), 0xE)
        Local0 = T002 ()
        CHEK (DerefOf (Local0 [0]), 0x6)
        Local0 = T003 ()
        CHEK (DerefOf (Local0 [0]), 0x7)
        CHEK (DerefOf (Local0 [1]), 0x5)
        CHEK (DerefOf (Local0 [2]), 0x0)
        CHEK (DerefOf (Local0 [3]), 0x0)
        CHEK (DerefOf (Local0 [4]), 0x4D2)
        CHEK (DerefOf (Local0 [5]), 0x1234)
        Local0 = T004 ()
        CHEK (DerefOf (Local0 [0]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [1]), 0x0)
        CHEK (DerefOf (Local0 [2]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [3]), 0x0)
        CHEK (DerefOf (Local0 [4]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [5]), 0x0)
        CHEK (DerefOf (Local0 [6]), 0x0)
        CHEK (DerefOf (Local0 [7]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [8]), 0x0)
        Local0 = T005 ()
        CHEK (DerefOf (Local0 [0]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [1]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [2]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [3]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [4]), 0xFFFFFFFF)
        Local0 = T006 ()
        CHEK (DerefOf (Local0 [0]), 0x19)
        CHEK (DerefOf (Local0 [1]), 0x8)
        Local0 = T007 ()
        CHEK (DerefOf (Local0 [0]), 0x375F00)
        Local0 = T008 ()
        CHEK (DerefOf (Local0 [0]), 0x5)
        CHEK (DerefOf (Local0 [1]), 0x55)
        CHEK (DerefOf (Local0 [2]), 0x2ABC)
        CHEK (DerefOf (Local0 [3]), Buffer () { 0x55, 0x44, 0x33, 0x22, 0x00 })
        Local0 = T009 ()
        CHEK (DerefOf (Local0 [0]), Buffer () { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0F })
        Local0 = T010 ()
        CHEK (DerefOf (Local0 [0]), 0x1F)
        CHEK (DerefOf (Local0 [1]), 0x7654321)
        CHEK (DerefOf (Local0 [2]), Buffer () { 0xAA, 0xAA, 0xAA, 0xAA, 0x00 })
        Local0 = T011 ()
        CHEK (DerefOf (Local0 [0]), 0x0)
        CHEK (DerefOf (Local0 [1]), 0xA)
        Local0 = T012 ()
        CHEK (DerefOf (Local0 [0]), 0x5)
        CHEK (DerefOf (Local0 [1]), 0x42)
        CHEK (DerefOf (Local0 [2]), 0x6)
        CHEK (DerefOf (Local0 [3]), 0x43)
        CHEK (DerefOf (Local0 [4]), 0x43)
        Local0 = T013 ()
        CHEK (DerefOf (Local0 [0]), 0x99)
        CHEK (DerefOf (Local0 [1]), 0x3)
        Local0 = T014 ()
        CHEK (DerefOf (Local0 [0]), "ab")
        CHEK (DerefOf (Local0 [1]), "x0000001F")
        CHEK (DerefOf (Local0 [2]), Buffer () { 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00 })
        CHEK (DerefOf (Local0 [3]), Buffer () { 0x01, 0x02, 0x03 })
        CHEK (DerefOf (Local0 [4]), "q0x01 0x02")
        CHEK (DerefOf (Local0 [5]), Buffer () { 0x05, 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 })
        CHEK (DerefOf (Local0 [6]), Buffer () { 0x09, 0x61, 0x62, 0x00 })
        CHEK (DerefOf (Local0 [7]), Buffer () { 0x09, 0x03, 0x00, 0x00, 0x00 })
        Local0 = T015 ()
        CHEK (DerefOf (Local0 [0]), "0000001F")
        CHEK (DerefOf (Local0 [1]), "1234")
        CHEK (DerefOf (Local0 [2]), "0x01,0xAB")
        CHEK (DerefOf (Local0 [3]), "1,200")
        CHEK (DerefOf (Local0 [4]), 0x1F)
        CHEK (DerefOf (Local0 [5]), 0x7B)
        CHEK (DerefOf (Local0 [6]), 0x201)
        CHEK (DerefOf (Local0 [7]), Buffer () { 0x34, 0x12, 0x00, 0x00 })
        CHEK (DerefOf (Local0 [8]), Buffer () { 0x61, 0x62, 0x00 })
        CHEK (DerefOf (Local0 [9]), "AB")
        CHEK (DerefOf (Local0 [10]), "AB")
        CHEK (DerefOf (Local0 [11]), "ab")
        Local0 = T016 ()
        CHEK (DerefOf (Local0 [0]), "cde")
        CHEK (DerefOf (Local0 [1]), Buffer () { 0x02, 0x03 })
        CHEK (DerefOf (Local0 [2]), "bc")
        Local0 = T017 ()
        CHEK (DerefOf (Local0 [0]), 0x2)
        CHEK (DerefOf (Local0 [1]), 0x9)
        CHEK (DerefOf (Local0 [2]), 0x3)
        Local0 = T018 ()
        CHEK (DerefOf (Local0 [0]), Buffer () { 0x01, 0xEE, 0x03 })
        Local0 = T019 ()
        CHEK (DerefOf (Local0 [0]), 0x4D)
        Local0 = T020 ()
        CHEK (DerefOf (Local0 [0]), 0x4D)
        Local0 = T021 ()
        CHEK (DerefOf (Local0 [0]), "00000055")
        CHEK (DerefOf (Local0 [1]), "ab12")
        Local0 = T022 ()
        CHEK (DerefOf (Local0 [0]), 0x1F)
        Local0 = T023 ()
        CHEK (DerefOf (Local0 [0]), Buffer () { 0x22, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 })
        CHEK (DerefOf (Local0 [1]), Buffer () { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 })
        Local0 = T024 ()
        CHEK (DerefOf (Local0 [0]), 0x1)
        CHEK (DerefOf (Local0 [1]), 0x2)
        CHEK (DerefOf (Local0 [2]), 0x3)
        CHEK (DerefOf (Local0 [3]), 0x4)
        CHEK (DerefOf (Local0 [4]), 0x5)
        CHEK (DerefOf (Local0 [5]), 0xA)
        CHEK (DerefOf (Local0 [6]), 0x8)
        CHEK (DerefOf (Local0 [7]), 0x6)
        CHEK (DerefOf (Local0 [8]), 0x9)
        CHEK (DerefOf (Local0 [9]), 0x7)
        CHEK (DerefOf (Local0 [10]), 0x0)
        Local0 = T025 ()
        CHEK (DerefOf (Local0 [0]), 0x4)
        CHEK (DerefOf (Local0 [1]), 0x8)
        CHEK (DerefOf (Local0 [2]), 0x5)
        CHEK (DerefOf (Local0 [3]), 0x0)
        CHEK (DerefOf (Local0 [4]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [5]), 0x1234)
        Local0 = T026 ()
        CHEK (DerefOf (Local0 [0]), 0x2)
        CHEK (DerefOf (Local0 [1]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [2]), 0x4)
        CHEK (DerefOf (Local0 [3]), 0x2)
        CHEK (DerefOf (Local0 [4]), 0x2)
        Local0 = T027 ()
        CHEK (DerefOf (Local0 [0]), 0x6050403)
        CHEK (DerefOf (Local0 [1]), Buffer () { 0x20, 0x00 })
        CHEK (DerefOf (Local0 [2]), 0x1)
        CHEK (DerefOf (Local0 [3]), Buffer () { 0x31, 0x12, 0xDD, 0xCC, 0xBB, 0xAA, 0x07, 0x08 })
        Local0 = T028 ()
        CHEK (DerefOf (Local0 [0]), 0x7)
        Local0 = T029 ()
        CHEK (DerefOf (Local0 [0]), 0xE)
        Local0 = T030 ()
        CHEK (DerefOf (Local0 [0]), 0x2)
        Local0 = T031 ()
        CHEK (DerefOf (Local0 [0]), 0x13)
        CHEK (DerefOf (Local0 [1]), 0x13)
        CHEK (DerefOf (Local0 [2]), 0x6)
        Local0 = T032 ()
        CHEK (DerefOf (Local0 [0]), 0xFFFFFFFF)
        CHEK (DerefOf (Local0 [1]), 0x0)
        CHEK (DerefOf (Local0 [2]), 0x2)
        Local0 = T033 ()
        Local0 = T034 ()
        CHEK (DerefOf (Local0 [0]), 0x4)
        CHEK (DerefOf (Local0 [1]), 0x63)
        Local0 = T035 ()
        CHEK (DerefOf (Local0 [0]), 0x6)
        Local0 = T036 ()
        CHEK (DerefOf (Local0 [0]), Buffer () { 0x47, 0x01, 0x01, 0x00, 0x01, 0x00, 0x01, 0x01, 0x22, 0x08, 0x00, 0x79, 0x00 })
        Local0 = T037 ()
        CHEK (DerefOf (Local0 [0]), "text")
        CHEK (DerefOf (Local0 [1]), "aXc")
        CHEK (DerefOf (Local0 [2]), "ab12")
        Local0 = T038 ()
        CHEK (DerefOf (Local0 [0]), 0x0)
        CHEK (DerefOf (Local0 [1]), 0x0)
        Local0 = T039 ()
        CHEK (DerefOf (Local0 [0]), 0x3)
        Local0 = T040 ()
        CHEK (DerefOf (Local0 [0]), 0x0)
        CHEK (DerefOf (Local0 [1]), 0xFFFFFFFF)
        Local0 = T041 ()
        CHEK (DerefOf (Local0 [0]), 0x7)
        CHEK (DerefOf (Local0 [1]), 0x2)
        CHEK (DerefOf (Local0 [2]), 0x4)
        Local0 = T042 ()
        CHEK (DerefOf (Local0 [0]), 0x0)
        CHEK (DerefOf (Local0 [1]), 0x0)
        Local0 = T043 ()
        CHEK (DerefOf (Local0 [0]), 0x77)
        CHEK (DerefOf (Local0 [1]), 0x1234)
        Local0 = T044 ()
        CHEK (DerefOf (Local0 [0]), 0x5)
        CHEK (DerefOf (Local0 [1]), 0xA)
        Local0 = T045 ()
        CHEK (DerefOf (Local0 [0]), Buffer () { 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 })
        Local0 = T046 ()
        CHEK (DerefOf (Local0 [0]), "0x01 0x02 0x1F")
        Local0 = T047 ()
        CHEK (DerefOf (Local0 [0]), 0x3)
        CHEK (DerefOf (Local0 [1]), 0x0)
        CHEK (DerefOf (Local0 [2]), 0x1)
        Local0 = T048 ()
        CHEK (DerefOf (Local0 [0]), 0x0)
    }

    /* Physical memory that the memory map calls usable and the kernel never gives away. */
    OperationRegion (KRAM, SystemMemory, 0xF00000, 4)
    Field (KRAM, DWordAcc, NoLock, Preserve) { KMEM, 32 }
    /* Around a sleep, DDR-1244 section 9.1. */
    Method (_PTS, 1) { \_SB.BTEC.NOTE = 0x10 + Arg0 }
    Method (_WAK, 1) { \_SB.BTEC.NOTE = 0x20 + Arg0; Return (0) }
    Method (DEEP, 1) { Return (DEEP (Arg0 + 1)) }

    Scope (\_SB)
    {
        Device (BTEC)
        {
            Name (_HID, EisaId ("PNP0C09"))
            Name (_CRS, ResourceTemplate () { IO (Decode16, 0x2E8, 0x2E8, 0, 1) IO (Decode16, 0x2ED, 0x2ED, 0, 1) })
            Name (REGD, 0)
            Method (_REG, 2) { If (Arg0 == 3) { REGD = Arg1 } }
            OperationRegion (ECRM, EmbeddedControl, 0, 0x100)
            Field (ECRM, ByteAcc, NoLock, Preserve)
            {
                BAIN, 1, ACIN, 1, , 2, STAT, 3, , 1,
                MODE, 8, RATE, 16, LEFT, 16, FULL, 16, DSGN, 16, VOLT, 16, ECHO, 8, NOTE, 8
            }
        }
        Device (BTAC)
        {
            Name (_HID, "ACPI0003")
            Method (_PSR, 0) { Return (^^BTEC.ACIN) }
        }
        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, 0)
            Name (PBIX, Package () { 1, 0, 0, 0, 1, 10800, 0, 0, 300, 95000, 0xFFFFFFFF, 0xFFFFFFFF, 1000, 100, 1, 1, "M", "S", "LION", "PRADY" })
            Name (PBST, Package () { 0, 0, 0, 0 })
            Method (_STA, 0) { If (^^BTEC.REGD && ^^BTEC.BAIN) { Return (0x1F) } Return (0x0F) }
            Method (_BIX, 0) { PBIX [2] = ^^BTEC.DSGN; PBIX [3] = ^^BTEC.FULL; Return (PBIX) }
            Method (_BST, 0, Serialized)
            {
                Local0 = ^^BTEC.MODE
                If (Local0 == 1) { While (One) { Local0++ } }
                If (Local0 == 2) { KMEM = 0x5A5A5A5A }
                If (Local0 == 3) { Local1 = DEEP (0) }
                If (Local0 == 4) { Local2 = 0x40000000; Local1 = Buffer (Local2) { } }
                If (Local0 == 5) { Local2 = 99; Local1 = Buffer () { 1, 2, 3, 4 }; Local3 = DerefOf (Local1 [Local2]) }
                PBST [0] = ^^BTEC.STAT
                PBST [1] = ^^BTEC.RATE
                PBST [2] = ^^BTEC.LEFT
                PBST [3] = ^^BTEC.VOLT
                ^^BTEC.ECHO = ~DerefOf (PBST [3])
                Return (PBST)
            }
        }
        Device (BAT1)       /* the older method, and little is known */
        {
            Name (_HID, "PNP0C0A")
            Name (_UID, 1)
            Method (_BIF, 0) { Return (Package () { 1, 4400, 0xFFFFFFFF, 1, 11100, 0, 0, 1, 1, "M", "S", "LION", "PRADY" }) }
            Method (_BST, 0) { Return (Package () { 1, 0xFFFFFFFF, 2200, 0xFFFFFFFF }) }
        }
        Device (BAT2)       /* the self-check: rate = right results, left = wrong ones */
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, 2)
            Name (PBST, Package () { 0, 0, 0, 0 })
            Method (_BIF, 0) { Return (Package () { 0, 1000, 1000, 1, 1, 0, 0, 1, 1, "", "", "", "" }) }
            Method (_BST, 0) { SELF (); PBST [1] = GOOD; PBST [2] = BADN; Return (PBST) }
        }
    }
}
