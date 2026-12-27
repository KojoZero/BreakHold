#pragma once

namespace rb::save_watch {
// File-save tasks (docs/notes/08-rollback-window.md, "SYSTEMDATA save"). FUN_140ebaac0 (+0xebaac0, prologue
// 40 55 56 57 41 56 41 57 48 8D 6C 24 C9 48 81 EC 00 01 00 00) constructs the task object (vtbl +0x4ca61a0;
// vtbl+8 = the writer FUN_14371a0c0, which serialises into heap +0x870 and writes a temp file, then
// MoveFileExW). A file-I/O worker (FUN_140ebc2e0) runs the queued tasks. Loopback rollback 2026-12-17: heap +0x870
// (2 MB) held ~7 copies of SYSTEMDATA (206048 bytes) when the 8th failed (NULL, crash at +0x3655c64).
// Logs every task created: thread, ring frame, whether a test step / rollback re-run is running, the stack.
// ini [debug] save_watch (default 1).
void install();
}  // namespace rb::save_watch
