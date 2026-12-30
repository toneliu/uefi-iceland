/** @file
  Optional watchdog coordination protocol exported by Opd2513UfsLogDxe
  so the interactive UniXNU boot menu can cancel the 25s BDS fallback
  timer and ping the Gunyah EL2 watchdog while the user selects an OS.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef ICELAND_MENU_WDT_H_
#define ICELAND_MENU_WDT_H_

#define ICELAND_MENU_WDT_PROTOCOL_GUID \
  { 0x2513cafe, 0x8850, 0x4b00, { 0x91, 0x22, 0x69, 0x63, 0x65, 0x6c, 0x61, 0x6e } }

#define ICELAND_MENU_WDT_REVISION  1U

typedef
EFI_STATUS
(EFIAPI *ICELAND_MENU_WDT_CANCEL_BDS_TIMER)(
  VOID
  );

typedef
EFI_STATUS
(EFIAPI *ICELAND_MENU_WDT_KICK_GUNYAH)(
  VOID
  );

typedef struct {
  UINT32                              Revision;
  ICELAND_MENU_WDT_CANCEL_BDS_TIMER   CancelBdsTimer;
  ICELAND_MENU_WDT_KICK_GUNYAH        KickGunyahWdt;
} ICELAND_MENU_WDT_PROTOCOL;

extern EFI_GUID  gIcelandMenuWdtProtocolGuid;

#endif /* ICELAND_MENU_WDT_H_ */
