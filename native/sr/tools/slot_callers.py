"""Lists the calls a game module (engine.dll, client.dll) makes through the IStudioRender vtable.

The interface pointer is found the way the modules get it: the code that passes the "VStudioRender0nn" version string to
CreateInterface stores the result in a global. Every function that loads that global, then loads the vtable from it and calls
through a slot, is a caller of that slot. The output groups the call sites by slot (the slot numbers of
sr/gmod/istudiorender_gmod.h) and names the containing function from the exception table.

    python slot_callers.py <module.dll> [--slot N ...] [--functions]

Needs the pefile and capstone packages. Reads the module only; nothing is executed or written.
"""
import argparse
import bisect
import collections
import struct
import sys

import capstone
import pefile
from capstone import x86

SLOT_COUNT = 53
WINDOW = 40            # instructions a loaded pointer is followed for
VERSION_PREFIX = b"VStudioRender0"


def load_sections(pe):
    sections = []
    for section in pe.sections:
        data = section.get_data()
        sections.append((pe.OPTIONAL_HEADER.ImageBase + section.VirtualAddress, data, section))
    return sections


def read_va(sections, va, size):
    for base, data, _ in sections:
        if base <= va and va + size <= base + len(data):
            return data[va - base:va - base + size]
    return None


def function_table(pe):
    """Function start addresses from the exception directory, sorted."""
    base = pe.OPTIONAL_HEADER.ImageBase
    directory = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    if not directory.VirtualAddress:
        return []
    raw = pe.get_data(directory.VirtualAddress, directory.Size)
    starts = [base + struct.unpack_from("<I", raw, offset)[0] for offset in range(0, len(raw) - 11, 12)]
    return sorted(starts)


def containing(starts, va):
    index = bisect.bisect_right(starts, va) - 1
    return starts[index] if index >= 0 else None


def executable_sections(sections):
    return [(base, data) for base, data, section in sections if section.Characteristics & 0x20000000]


def rip_target(instruction, operand):
    return instruction.address + instruction.size + operand.mem.disp


def is_rip_memory(operand):
    return operand.type == x86.X86_OP_MEM and operand.mem.base == x86.X86_REG_RIP


def sweep(executables):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    for base, data in executables:
        offset = 0
        while offset < len(data):
            produced = False
            for instruction in md.disasm(data[offset:], base + offset):
                produced = True
                yield instruction
            if not produced:
                offset += 1
            else:
                offset = len(data)   # disasm stops at the first undecodable byte: restart after it
                break


def instructions(executables):
    """All instructions of the executable sections, resynchronising after undecodable bytes."""
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    for base, data in executables:
        position = 0
        while position < len(data):
            last = position
            for instruction in md.disasm(data[position:], base + position):
                last = instruction.address - base + instruction.size
                yield instruction
            position = last + 1 if last == position else last + 1


def find_globals(sections, executables):
    """Globals the module stores the studio render interface in."""
    string_addresses = []
    for base, data, _ in sections:
        start = 0
        while True:
            at = data.find(VERSION_PREFIX, start)
            if at < 0:
                break
            string_addresses.append(base + at)
            start = at + 1
    wanted = set(string_addresses)
    found = collections.OrderedDict()
    after_lea = 0             # instructions left to reach the factory call that follows the version string
    after_call = 0            # instructions left to find the store of its result
    string = 0
    for instruction in instructions(executables):
        if instruction.mnemonic == "lea" and len(instruction.operands) == 2 and is_rip_memory(instruction.operands[1]) \
                and rip_target(instruction, instruction.operands[1]) in wanted:
            after_lea, after_call = 8, 0
            string = rip_target(instruction, instruction.operands[1])
            continue
        if after_call:
            after_call -= 1
            if instruction.mnemonic == "mov" and len(instruction.operands) == 2 and is_rip_memory(instruction.operands[0]) \
                    and instruction.operands[1].type == x86.X86_OP_REG and instruction.operands[1].reg == x86.X86_REG_RAX:
                found[rip_target(instruction, instruction.operands[0])] = string
        elif after_lea:
            after_lea -= 1
            if instruction.mnemonic == "call":
                after_lea, after_call = 0, 4
    return list(found.items())


def scan(executables, interface_globals):
    """(call address, slot, global) for every call through a slot of a pointer loaded from one of the globals."""
    targets = set(interface_globals)
    calls = []
    interface_regs = {}      # register -> (loaded at, global)
    vtable_regs = {}
    counter = 0
    for instruction in instructions(executables):
        counter += 1
        for table in (interface_regs, vtable_regs):
            for reg in [r for r, (born, _) in table.items() if counter - born > WINDOW]:
                del table[reg]
        mnemonic = instruction.mnemonic
        operands = instruction.operands
        if mnemonic == "mov" and len(operands) == 2 and operands[0].type == x86.X86_OP_REG:
            destination = operands[0].reg
            source = operands[1]
            if is_rip_memory(source) and rip_target(instruction, source) in targets:
                interface_regs[destination] = (counter, rip_target(instruction, source))
                vtable_regs.pop(destination, None)
                continue
            if source.type == x86.X86_OP_REG and source.reg in interface_regs:
                interface_regs[destination] = (counter, interface_regs[source.reg][1])
                continue
            if source.type == x86.X86_OP_REG and source.reg in vtable_regs:
                vtable_regs[destination] = (counter, vtable_regs[source.reg][1])
                continue
            if source.type == x86.X86_OP_MEM and source.mem.base in interface_regs and source.mem.index == 0 and source.mem.disp == 0:
                vtable_regs[destination] = (counter, interface_regs[source.mem.base][1])
                if destination != source.mem.base:
                    pass
                else:
                    interface_regs.pop(destination, None)
                continue
            interface_regs.pop(destination, None)
            vtable_regs.pop(destination, None)
            continue
        if mnemonic == "call" and len(operands) == 1 and operands[0].type == x86.X86_OP_MEM:
            memory = operands[0].mem
            if memory.base in vtable_regs and memory.index == 0 and memory.disp % 8 == 0 and 0 <= memory.disp // 8 < SLOT_COUNT:
                calls.append((instruction.address, memory.disp // 8, vtable_regs[memory.base][1]))
            continue
        if mnemonic == "call":
            interface_regs.clear()
            vtable_regs.clear()
    return calls


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("module")
    parser.add_argument("--slot", type=int, action="append", help="only these slots")
    parser.add_argument("--functions", action="store_true", help="list the containing functions instead of the call sites")
    arguments = parser.parse_args()

    pe = pefile.PE(arguments.module)
    sections = load_sections(pe)
    executables = executable_sections(sections)
    interface_globals = find_globals(sections, executables)
    if not interface_globals:
        print("no global holding the studio render interface was found", file=sys.stderr)
        return 1
    for address, string in interface_globals:
        print("interface global %#x (version string at %#x)" % (address, string))
    calls = scan(executables, [address for address, _ in interface_globals])
    starts = function_table(pe)
    by_slot = collections.defaultdict(list)
    for address, slot, _ in calls:
        if arguments.slot and slot not in arguments.slot:
            continue
        by_slot[slot].append(address)
    for slot in sorted(by_slot):
        sites = by_slot[slot]
        if arguments.functions:
            functions = sorted({containing(starts, site) or 0 for site in sites})
            print("slot %2d: %d call(s) in %d function(s): %s" % (slot, len(sites), len(functions), " ".join("%#x" % f for f in functions)))
        else:
            print("slot %2d: %s" % (slot, " ".join("%#x(%#x)" % (site, containing(starts, site) or 0) for site in sites)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
