# Working rules

Read STYLE.md first and follow it for every file you touch.

- Never guess. Register behaviour comes from the firmware, a hardware measurement or a named source such as Rockbox. Mark a value without one as assumed in its comment.
- Launch and drive RepriseOS VMs with [`tools/ipodvm`](tools/ipodvm/README.md). Follow [Testing](docs/ipod/testing.md) before you conclude that input or navigation is broken.
- Verify a change in a VM before you say that it works. Check a screenshot or `ipodvm screen` after each important input. For audio, check that the recording contains sound.
- Quit only VMs you launched. Other sessions can have VMs running.
- Give each VM its own name and disk. Keep QMP and the GDB stub on local Unix sockets.
- Never install firmware on an iPod as part of an emulator test. A VM does not replace a test on an iPod for audio, timing, memory or power.
- Never commit Apple firmware, decrypted firmware, disk images, or the identity of an iPod: boot flash dumps, SysInfo blocks, serial numbers and FireWire IDs.
- Do not add GPL-3.0-only code to QEMU or its plugins. QEMU is GPL-2.0. That includes code from RepriseOS.
- Credit every source in the file header and in NOTICE.
- Change QEMU's own files only when a machine needs it, and keep the change small.
- Keep the change to what was asked. Put unrelated findings in the conversation.
- Commit and push only when asked. No generated-by trailers in commit messages.
