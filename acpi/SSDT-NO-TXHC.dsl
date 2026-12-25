/* Copyright (c) 2026 KSLengYu
 * SPDX-License-Identifier: BSD-2-Clause */

/*
 * SSDT-NO-TXHC.dsl
 * Hide _SB.PC00.TXHC (00:0D.0, 8086:7ec0) ONLY under macOS (_OSI("Darwin"))
 * so OC-HV Ring -1 keeps exclusive ownership of xHCI DbC while Windows retains
 * native Type-C functionality.
 */
DefinitionBlock ("", "SSDT", 2, "OCHV", "NOTXHC", 0x00001000)
{
    External (_SB_.PC00.TXHC, DeviceObj)

    Scope (_SB.PC00.TXHC)
    {
        Method (_STA, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (Zero)
            }
            Return (0x0F)
        }
    }
}
