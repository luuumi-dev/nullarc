/*
 * Intel ACPI Component Architecture
 * AML/ASL+ Disassembler version 20260930 (64-bit version)
 * Copyright (c) 2000 - 2026 Intel Corporation
 *
 * Disassembling to symbolic ASL+ operators
 *
 * Lenovo 83D3
 *
 * Original Table Header:
 *     Signature        "SSDT"
 *     Length           0x00000E5F (3679)
 *     Revision         0x01
 *     Checksum         0x3D
 *     OEM ID           "LENOVO"
 *     OEM Table ID     "CB-01   "
 *     OEM Revision     0x00000001 (1)
 *     Compiler ID      "ACPI"
 *     Compiler Version 0x00040000 (262144)
 */
DefinitionBlock ("", "SSDT", 1, "LENOVO", "CB-01   ", 0x00000001)
{
    External (_SB_.ALIB, MethodObj)    // 2 Arguments
    External (_SB_.PCI0.GPP6, DeviceObj)
    External (_SB_.PCI0.GPP6.WLAN, DeviceObj)
    External (_SB_.PCI0.GPP6.WLAN.WFTY, IntObj)
    External (_SB_.PCI0.LPC0.EC0_.GPO3, FieldUnitObj)
    External (_SB_.PCI0.LPC0.EC0_.GPOE, FieldUnitObj)
    External (M000, MethodObj)    // 1 Arguments
    External (M017, MethodObj)    // 6 Arguments
    External (M018, MethodObj)    // 7 Arguments
    External (M037, DeviceObj)
    External (M046, IntObj)
    External (M047, IntObj)
    External (M050, DeviceObj)
    External (M051, DeviceObj)
    External (M052, DeviceObj)
    External (M053, DeviceObj)
    External (M054, DeviceObj)
    External (M055, DeviceObj)
    External (M056, DeviceObj)
    External (M057, DeviceObj)
    External (M058, DeviceObj)
    External (M059, DeviceObj)
    External (M062, DeviceObj)
    External (M068, DeviceObj)
    External (M069, DeviceObj)
    External (M070, DeviceObj)
    External (M071, DeviceObj)
    External (M072, DeviceObj)
    External (M074, DeviceObj)
    External (M075, DeviceObj)
    External (M076, DeviceObj)
    External (M077, DeviceObj)
    External (M078, DeviceObj)
    External (M079, DeviceObj)
    External (M080, DeviceObj)
    External (M081, DeviceObj)
    External (M082, FieldUnitObj)
    External (M083, FieldUnitObj)
    External (M084, FieldUnitObj)
    External (M085, FieldUnitObj)
    External (M086, FieldUnitObj)
    External (M087, FieldUnitObj)
    External (M088, FieldUnitObj)
    External (M089, FieldUnitObj)
    External (M090, FieldUnitObj)
    External (M091, FieldUnitObj)
    External (M092, FieldUnitObj)
    External (M093, FieldUnitObj)
    External (M094, FieldUnitObj)
    External (M095, FieldUnitObj)
    External (M096, FieldUnitObj)
    External (M097, FieldUnitObj)
    External (M098, FieldUnitObj)
    External (M099, FieldUnitObj)
    External (M100, FieldUnitObj)
    External (M101, FieldUnitObj)
    External (M102, FieldUnitObj)
    External (M103, FieldUnitObj)
    External (M104, FieldUnitObj)
    External (M105, FieldUnitObj)
    External (M106, FieldUnitObj)
    External (M107, FieldUnitObj)
    External (M108, FieldUnitObj)
    External (M109, FieldUnitObj)
    External (M110, FieldUnitObj)
    External (M115, BuffObj)
    External (M116, BuffFieldObj)
    External (M117, BuffFieldObj)
    External (M118, BuffFieldObj)
    External (M119, BuffFieldObj)
    External (M120, BuffFieldObj)
    External (M122, FieldUnitObj)
    External (M127, DeviceObj)
    External (M128, FieldUnitObj)
    External (M131, FieldUnitObj)
    External (M132, FieldUnitObj)
    External (M133, FieldUnitObj)
    External (M134, FieldUnitObj)
    External (M135, FieldUnitObj)
    External (M136, FieldUnitObj)
    External (M220, FieldUnitObj)
    External (M221, FieldUnitObj)
    External (M226, FieldUnitObj)
    External (M227, DeviceObj)
    External (M229, FieldUnitObj)
    External (M231, FieldUnitObj)
    External (M233, FieldUnitObj)
    External (M235, FieldUnitObj)
    External (M23A, FieldUnitObj)
    External (M251, FieldUnitObj)
    External (M280, FieldUnitObj)
    External (M290, FieldUnitObj)
    External (M29A, FieldUnitObj)
    External (M310, FieldUnitObj)
    External (M31C, FieldUnitObj)
    External (M320, FieldUnitObj)
    External (M321, FieldUnitObj)
    External (M322, FieldUnitObj)
    External (M323, FieldUnitObj)
    External (M324, FieldUnitObj)
    External (M325, FieldUnitObj)
    External (M326, FieldUnitObj)
    External (M327, FieldUnitObj)
    External (M328, FieldUnitObj)
    External (M329, DeviceObj)
    External (M32A, DeviceObj)
    External (M32B, DeviceObj)
    External (M330, DeviceObj)
    External (M331, FieldUnitObj)
    External (M378, FieldUnitObj)
    External (M379, FieldUnitObj)
    External (M380, FieldUnitObj)
    External (M381, FieldUnitObj)
    External (M382, FieldUnitObj)
    External (M383, FieldUnitObj)
    External (M384, FieldUnitObj)
    External (M385, FieldUnitObj)
    External (M386, FieldUnitObj)
    External (M387, FieldUnitObj)
    External (M388, FieldUnitObj)
    External (M389, FieldUnitObj)
    External (M390, FieldUnitObj)
    External (M391, FieldUnitObj)
    External (M392, FieldUnitObj)
    External (M402, MethodObj)    // 3 Arguments
    External (M404, BuffObj)
    External (M408, MutexObj)
    External (M414, FieldUnitObj)
    External (M444, FieldUnitObj)
    External (M449, FieldUnitObj)
    External (M453, FieldUnitObj)
    External (M454, FieldUnitObj)
    External (M455, FieldUnitObj)
    External (M456, FieldUnitObj)
    External (M457, FieldUnitObj)
    External (M460, MethodObj)    // 7 Arguments
    External (M4C0, FieldUnitObj)
    External (M4F0, FieldUnitObj)
    External (M610, FieldUnitObj)
    External (M620, FieldUnitObj)
    External (M631, FieldUnitObj)
    External (M652, FieldUnitObj)
    External (WLD3, IntObj)

    Scope (\_SB.PCI0.GPP6)
    {
        Method (_S0W, 0, NotSerialized)  // _S0W: S0 Device Wake State
        {
            Local0 = 0x04
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6._S0W : %x\n", Local0, Zero, Zero, Zero, Zero, Zero)
            Return (Local0)
        }

        Method (_PRW, 0, NotSerialized)  // _PRW: Power Resources for Wake
        {
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6._PRW Return GPRW (0xE, 0x4)\n", Zero, Zero, Zero, Zero, Zero, Zero)
            Return (Package (0x02)
            {
                0x0E,
                0x04
            })
        }

        Method (_DSW, 3, NotSerialized)  // _DSW: Device Sleep Wake
        {
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6._DSW\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }

        Method (P_ON, 0, NotSerialized)
        {
            M460 ("PLA-ASL-_SB.PCI0.GPP6.P_ON - start\n", Zero, Zero, Zero, Zero, Zero, Zero)
            Local1 = \_SB.PCI0.LPC0.EC0.GPO3 /* External reference */
            Local1 &= 0x20
            M460 ("PLA-ASL-_SB.PCI0.GPP6.P_ON.RstPin : %d\n", Local1, Zero, Zero, Zero, Zero, Zero)
            M460 ("  PLA-ASL-_SB.PCI0.GPP6.P_ON.OnSeq \n", Zero, Zero, Zero, Zero, Zero, Zero)
            Local2 = \_SB.PCI0.LPC0.EC0.GPO3 /* External reference */
            Local3 = (Local2 | 0x20)
            \_SB.PCI0.LPC0.EC0.GPO3 = Local3
            Sleep (One)
            \_SB.ALIB (0x13, 0x12)
            Sleep (One)
            Local1 = Zero
            Local2 = 0x2775
            While ((((Local1 & 0x28) != 0x20) && (Local2 > Zero)))
            {
                Local1 = M017 (Zero, 0x02, 0x02, 0x6B, Zero, 0x08)
                Local2 = (Local2 - One)
                Stall (0x63)
            }

            Sleep (0x64)
            M460 ("PLA-ASL-_SB.PCI0.GPP6.P_ON - end\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }

        Method (P_OF, 0, NotSerialized)
        {
            M460 ("PLA-ASL-_SB.PCI0.GPP6.P_OF - start\n", Zero, Zero, Zero, Zero, Zero, Zero)
            Local1 = \_SB.PCI0.LPC0.EC0.GPO3 /* External reference */
            Local1 &= 0x20
            M460 ("  PLA-ASL-_SB.PCI0.GPP6.P_OF.RstPin: %d\n", Local1, Zero, Zero, Zero, Zero, Zero)
            M460 ("  PLA-ASL-_SB.PCI0.GPP6.P_OF.OffSeq \n", Zero, Zero, Zero, Zero, Zero, Zero)
            M402 (Zero, 0x02, 0x02)
            Local2 = M017 (Zero, 0x02, 0x02, 0x70, Zero, 0x10)
            M018 (Zero, 0x02, 0x02, 0x70, Zero, 0x10, (Local2 & 0xEFFF))
            \_SB.ALIB (0x12, 0x12)
            M018 (Zero, 0x02, 0x02, 0x70, Zero, 0x10, Local2)
            Local0 = \_SB.PCI0.LPC0.EC0.GPO3 /* External reference */
            Local1 = (Local0 & 0xDF)
            \_SB.PCI0.LPC0.EC0.GPO3 = Local1
            Sleep (One)
            M460 ("PLA-ASL-_SB.PCI0.GPP6.P_OF - end\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }

        PowerResource (PWSR, 0x00, 0x0000)
        {
            Name (PSTA, One)
            Method (_STA, 0, Serialized)  // _STA: Status
            {
                M000 (0x34AA)
                M460 ("PLA-ASL-_SB.PCI0.GPP6.PWSR._STA\n", Zero, Zero, Zero, Zero, Zero, Zero)
                Return (PSTA) /* \_SB_.PCI0.GPP6.PWSR.PSTA */
            }

            Method (_ON, 0, Serialized)  // _ON_: Power On
            {
                M000 (0x34D0)
                M460 ("PLA-ASL-_SB.PCI0.GPP6.PWSR._ON\n", Zero, Zero, Zero, Zero, Zero, Zero)
                If ((PSTA != One))
                {
                    If (CondRefOf (\WLD3))
                    {
                        If ((\WLD3 == One))
                        {
                            P_ON ()
                        }
                    }

                    PSTA = One
                }

                M000 (0x34D1)
            }

            Method (_OFF, 0, Serialized)  // _OFF: Power Off
            {
                M000 (0x34D3)
                M460 ("PLA-ASL-_SB.PCI0.GPP6.PWSR._OFF\n", Zero, Zero, Zero, Zero, Zero, Zero)
                If ((PSTA != Zero))
                {
                    If (CondRefOf (\WLD3))
                    {
                        If ((\WLD3 == One))
                        {
                            P_OF ()
                        }
                    }

                    PSTA = Zero
                }

                M000 (0x34D5)
            }
        }

        Name (_PR0, Package (0x01)  // _PR0: Power Resources for D0
        {
            PWSR,
        })
        Name (_PR3, Package (0x01)  // _PR3: Power Resources for D3hot
        {
            PWSR,
        })
        Method (_PS0, 0, Serialized)  // _PS0: Power State 0
        {
            M000 (0x3450)
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6._PS0\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }

        Method (_PS3, 0, Serialized)  // _PS3: Power State 3
        {
            M000 (0x3453)
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6._PS3\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }
    }

    Scope (\_SB.PCI0.GPP6.WLAN)
    {
        OperationRegion (PCIC, PCI_Config, Zero, 0x04)
        Field (PCIC, WordAcc, NoLock, Preserve)
        {
            DVID,   16,
            DDID,   16
        }

        Method (_S0W, 0, NotSerialized)  // _S0W: S0 Device Wake State
        {
            Local0 = 0x04
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6.WLAN._S0W : %x\n", Local0, Zero, Zero, Zero, Zero, Zero)
            Return (Local0)
        }

        Method (_DSW, 3, NotSerialized)  // _DSW: Device Sleep Wake
        {
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6.WLAN._DSW\n", Zero, Zero, Zero, Zero, Zero, Zero)
        }

        Method (AD3C, 0, NotSerialized)
        {
            Local0 = One
            M460 ("PLA-ASL-\\_SB.PCI0.GPP6.WLAN.AD3C : %x\n", Local0, Zero, Zero, Zero, Zero, Zero)
            Return (Local0)
        }

        OperationRegion (WLPC, PCI_Config, Zero, 0x90)
        Field (WLPC, ByteAcc, NoLock, Preserve)
        {
            WVID,   16,
            Offset (0x44),
            ICAP,   32,
            ICTR,   16,
            Offset (0x84),
            MCAP,   32,
            MCTR,   16
        }

        PowerResource (WRST, 0x05, 0x0000)
        {
            Method (_STA, 0, NotSerialized)  // _STA: Status
            {
                Return (One)
            }

            Method (_ON, 0, NotSerialized)  // _ON_: Power On
            {
            }

            Method (_OFF, 0, NotSerialized)  // _OFF: Power Off
            {
            }

            Method (_RST, 0, NotSerialized)  // _RST: Device Reset
            {
                If ((WVID == 0x14C3))
                {
                    If ((MCAP & 0x10000000))
                    {
                        Local0 = MCTR /* \_SB_.PCI0.GPP6.WLAN.MCTR */
                        Local0 |= 0x8000
                        MCTR = Local0
                    }
                }
                ElseIf ((ICAP & 0x10000000))
                {
                    Local0 = ICTR /* \_SB_.PCI0.GPP6.WLAN.ICTR */
                    Local0 |= 0x8000
                    ICTR = Local0
                }
            }
        }

        Method (_PRR, 0, NotSerialized)  // _PRR: Power Resource for Reset
        {
            Return (Package (0x01)
            {
                WRST,
            })
        }

        Name (MTDX, Package (0x1F)
        {
            0x4D,
            0x54,
            0x44,
            0x53,
            One,
            Zero,
            0x02,
            One,
            0x1E,
            0x1C,
            0x1C,
            0x1C,
            0x1C,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero,
            0x02,
            0x1E,
            0x1C,
            0x1C,
            0x1C,
            0x1C,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero
        })
        Name (MTDY, Package (0x1F)
        {
            0x4D,
            0x54,
            0x44,
            0x53,
            One,
            Zero,
            0x02,
            One,
            0x1E,
            0x1C,
            0x1C,
            0x1C,
            0x1C,
            0x1A,
            0x1A,
            0x1A,
            0x1A,
            0x1A,
            0x1A,
            0x02,
            0x1E,
            0x1C,
            0x1C,
            0x1C,
            0x1C,
            0x1A,
            0x1A,
            0x1A,
            0x1A,
            0x1A,
            0x1A
        })
        Name (MTCX, Package (0x0C)
        {
            0x4D,
            0x54,
            0x43,
            0x4C,
            One,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero,
            Zero
        })
        Name (MTCY, Package (0x0C)
        {
            0x4D,
            0x54,
            0x43,
            0x4C,
            One,
            One,
            0xFF,
            0xCF,
            0xEF,
            0x7B,
            Zero,
            Zero
        })
        Method (MTCL, 0, Serialized)
        {
            If ((WFTY == Zero))
            {
                Return (MTCX) /* \_SB_.PCI0.GPP6.WLAN.MTCX */
            }
            ElseIf ((WFTY == One))
            {
                Return (MTCY) /* \_SB_.PCI0.GPP6.WLAN.MTCY */
            }
        }

        Method (MTDS, 0, Serialized)
        {
            If ((WFTY == Zero))
            {
                Return (MTDX) /* \_SB_.PCI0.GPP6.WLAN.MTDX */
            }
            ElseIf ((WFTY == One))
            {
                Return (MTDY) /* \_SB_.PCI0.GPP6.WLAN.MTDY */
            }
        }

        Method (MTFG, 0, Serialized)
        {
            Name (MTDT, Package (0x0A)
            {
                0x4D,
                0x54,
                0x46,
                0x47,
                Zero,
                Zero,
                0x02,
                Zero,
                0x05,
                0x08
            })
            Return (MTDT) /* \_SB_.PCI0.GPP6.WLAN.MTFG.MTDT */
        }

        Method (RWRD, 0, Serialized)
        {
            Name (RWR1, Package (0x18)
            {
                0x52,
                0x54,
                One,
                One,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80
            })
            Name (RWR2, Package (0x30)
            {
                0x52,
                0x54,
                0x02,
                One,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x80,
                0x80,
                0x80,
                0x80,
                0x80,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68,
                0x68
            })
            If ((WFTY == 0x02))
            {
                Return (RWR2) /* \_SB_.PCI0.GPP6.WLAN.RWRD.RWR2 */
            }
            ElseIf ((WFTY == 0x03))
            {
                Return (RWR1) /* \_SB_.PCI0.GPP6.WLAN.RWRD.RWR1 */
            }
        }

        Method (RWSI, 0, Serialized)
        {
            Name (RWS1, Package (0x01)
            {
                One
            })
            Return (RWS1) /* \_SB_.PCI0.GPP6.WLAN.RWSI.RWS1 */
        }

        Method (_DSM, 4, Serialized)  // _DSM: Device-Specific Method
        {
            If ((Arg0 == ToUUID ("d2a8c3e8-4b69-4f00-82bd-fe8607803aa7") /* Unknown UUID */))
            {
                If ((Arg2 == Zero))
                {
                    If ((Arg1 == Zero))
                    {
                        Return (Buffer (One)
                        {
                             0x7F                                             // .
                        })
                    }
                    Else
                    {
                        Return (Buffer (One)
                        {
                             0x00                                             // .
                        })
                    }
                }

                If ((Arg2 == One))
                {
                    Return (Buffer (0x05)
                    {
                         0x52, 0x54, 0x4B, 0x01, 0x01                     // RTK..
                    })
                }

                If ((Arg2 == 0x03))
                {
                    If ((WFTY == 0x02))
                    {
                        Return (Buffer (One)
                        {
                             0x00                                             // .
                        })
                    }
                    ElseIf ((WFTY == 0x03))
                    {
                        Return (Buffer (One)
                        {
                             0x01                                             // .
                        })
                    }
                }

                If ((Arg2 == 0x04))
                {
                    Return (Buffer (0x10)
                    {
                        /* 0000 */  0x00, 0xE0, 0x4C, 0x00, 0x00, 0x05, 0x43, 0x4E,  // ..L...CN
                        /* 0008 */  0x49, 0x44, 0x50, 0x48, 0x54, 0x57, 0x56, 0x4E   // IDPHTWVN
                    })
                }
            }
            Else
            {
                Return (Buffer (One)
                {
                     0x00                                             // .
                })
            }
        }
    }
}
