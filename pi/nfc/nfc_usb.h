#pragma once

/* USB NFC readers: a thread that waits for a filament chip, reads it, decodes it
 * (tigertag.h) and shows it on the spool card (ui/spool_card.h).
 *
 * tiger-touch.conf, key `nfc`:
 *   auto    PC/SC first (pcscd with its CCID driver; the ACR122U is the reader
 *           this is built and tested for), then libnfc. The default.
 *   pcsc    PC/SC only.
 *   libnfc  libnfc only (pcscd must not hold the reader).
 *   none    no reader.
 * Key `nfc_fake` (or TT_NFC_FAKE), in desktop builds only (TT_NFC_TEST_CHIP): a
 * text file holding a chip as hex, the UID on the first line and the user memory
 * from page 4 on the next ones. Read again each time the file changes; for
 * trying the spool card without a reader. */
void nfc_usb_start(void);
