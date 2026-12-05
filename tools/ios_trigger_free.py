"""Allow FREE in the Japan 3.1 controller menu's L and R slots."""

from struct import unpack_from

from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from capstone.x86_const import X86_INS_JNE, X86_OP_IMM

from build_game import VERSIONS, sha256


def allow_free_on_triggers(source, destination):
    version = VERSIONS.get(sha256(source))
    if version is None or version["recipe"] != "doa3-jp":
        raise ValueError("The L/R FREE patch requires the original Japan 3.1 executable")

    image = bytearray(source.read_bytes())
    base, = unpack_from("<I", image, 0x104)
    count, section_table = unpack_from("<II", image, 0x11C)
    decoder = Cs(CS_ARCH_X86, CS_MODE_32)
    decoder.detail = True

    # Both directions skip FREE after the trigger-specific clamping step.
    # Keep that earlier step (which still excludes FREE STEP here), and jump
    # over only the final reassignment. The game's normal save and input paths
    # already accept FREE on these slots.
    for branch, join in ((0xC3FA1, 0xC3FA6), (0xC4050, 0xC4055)):
        for section in range(count):
            header = section_table - base + section * 56
            _, start, _, raw, size = unpack_from("<5I", image, header)
            if start <= branch and branch + 2 <= start + size:
                offset = raw + branch - start
                break
        else:
            raise ValueError("Controller menu branch is outside the file-backed sections")

        instruction = next(decoder.disasm(image[offset:offset + 2], branch), None)
        if (instruction is None or instruction.id != X86_INS_JNE
                or instruction.operands[0].type != X86_OP_IMM
                or instruction.operands[0].imm != join):
            raise ValueError("Controller menu branch does not match the Japan 3.1 layout")

        # Encode JMP rel8 with the same target and instruction size.
        image[offset:offset + 2] = bytes((0xEB, join - (branch + 2)))

    destination.write_bytes(image)
