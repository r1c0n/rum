#!/usr/bin/env python3
"""Check boots, memory/storage, CPU faults, IRQs, PS/2 input and commands."""
import argparse
import json
import os
import re
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time

TEST_RAM_SIZES = (64,)
BOOT_RAM_SIZES = (16, 64, 256, 1152)


FAULT_CASES = {
    "de": (0, 0, "Divide error"),
    "ud": (6, 0, "Invalid opcode"),
    "gp": (13, 0x30, "General protection fault"),
    "pf": (14, 0, "Page fault"),
}


PAGING_FAULTS = {
    "null": (0, 0, "paging_null_instruction"),
    "text": (3, "__text_start", "paging_text_instruction"),
    "rodata": (3, "paging_readonly_word", "paging_rodata_instruction"),
    "unmapped": (0, 0x40000000, "paging_unmapped_instruction"),
    "readonly": (3, 0x40000000, "paging_readonly_instruction"),
}


def qmp_command(stream, command, arguments=None):
    request = {"execute": command}
    if arguments is not None:
        request["arguments"] = arguments
    stream.write((json.dumps(request) + "\n").encode())
    stream.flush()
    while True:
        line = stream.readline()
        if not line:
            raise RuntimeError("QEMU closed its monitor")
        response = json.loads(line)
        if "error" in response:
            raise RuntimeError(str(response["error"]))
        if "return" in response:
            return response["return"]


def elf_symbols(path):
    data = path.read_bytes()
    if data[:6] != b"\x7fELF\x01\x01":
        raise RuntimeError(f"Expected a little-endian ELF32 kernel: {path}")
    header = struct.unpack_from("<16sHHIIIIIHHHHHH", data)
    sections = [struct.unpack_from("<10I", data, header[6] + i * header[11])
                for i in range(header[12])]
    symbols = {}
    for section in sections:
        if section[1] != 2:  # SHT_SYMTAB
            continue
        strings = sections[section[6]]
        names = data[strings[4]:strings[4] + strings[5]]
        for offset in range(section[4], section[4] + section[5], section[9]):
            name, address, _, _, _, _ = struct.unpack_from("<IIIBBH", data, offset)
            end = names.find(b"\0", name)
            if end > name:
                symbols[names[name:end].decode()] = address
    return symbols


def boot_layout_test(symbols):
    # Check the actual linked result against rum's unchanged boot contract.
    start, end = symbols["__kernel_start"], symbols["__kernel_end"]
    bottom, top = symbols["__boot_stack_bottom"], symbols["__boot_stack_top"]
    if start != 0x200000 or end % 4096 or not start < end <= 0x40000000:
        raise RuntimeError("Kernel exceeds its boot/identity layout")
    if not start <= bottom < top <= end or top - bottom != 16384 or bottom % 16 or top % 16:
        raise RuntimeError("Boot stack differs from its size/alignment/reservation contract")


def dump_ram(stream, address, length, path):
    response = qmp_command(stream, "human-monitor-command", {
        "command-line": f'pmemsave {address:#x} {length} "{path.as_posix()}"'
    })
    if response.strip():
        raise RuntimeError(f"Physical memory dump failed: {response}")
    data = path.read_bytes()
    if len(data) != length:
        raise RuntimeError(f"Incomplete memory dump: {path}")
    return data


def dump_virtual(stream, address, length, path):
    response = qmp_command(stream, "human-monitor-command", {
        "command-line": f'memsave {address:#x} {length} "{path.as_posix()}"'
    })
    if response.strip():
        raise RuntimeError(f"Virtual memory dump failed: {response}")
    data = path.read_bytes()
    if len(data) != length:
        raise RuntimeError("Incomplete virtual memory dump")
    return data


def physical_memory_test(stream, symbols, artifacts, mode, registers, serial_text, project):
    match = re.search(r"rum_memory_ok info=(\d+) usable=(\d+) managed=(\d+) free=(\d+) limit=(\d+) directory=(\d+)", serial_text)
    if not match:
        raise RuntimeError("Missing physical memory boot report")
    info_address, usable, managed_count, free, limit, directory_address = map(int, match.groups())
    cap, page_size = 1 << 30, 4096
    if not 0 < limit <= cap or limit % page_size:
        raise RuntimeError("Invalid identity window limit")
    controls = {name: int(value, 16) for name, value in re.findall(r"\b(CR[034])=([0-9a-fA-F]+)", registers)}
    if (controls.get("CR0", 0) & 0x80010000 != 0x80010000 or
            controls.get("CR3") != directory_address or controls.get("CR4", 0) & 0xB0):
        raise RuntimeError(f"Paging control registers incorrect: {controls}")
    # Derive allocator eligibility from the real bootloader map and metadata.
    info = dump_ram(stream, info_address, 116, artifacts / f"{mode}-multiboot.bin")
    words = struct.unpack_from("<22I", info)
    flags, map_length, map_address = words[0], words[11], words[12]
    if not flags & 0x40:
        raise RuntimeError("Bootloader did not provide a memory map")
    raw = dump_ram(stream, map_address, map_length, artifacts / f"{mode}-memory-map.bin")
    entries, offset = [], 0
    while offset < len(raw):
        size, address, length, kind = struct.unpack_from("<IQQI", raw, offset)
        if size < 20 or offset + size + 4 > len(raw):
            raise RuntimeError("Malformed QEMU memory map")
        entries.append((address, length, kind))
        offset += size + 4
    pages = set()
    for address, length, kind in entries:
        if kind == 1:
            pages.update(range((address + 4095) // 4096, min(address + length, cap) // 4096))

    def block(address, length):
        if length:
            pages.difference_update(range(address // 4096, (min(address + length, cap) + 4095) // 4096))

    for address, length, kind in entries:
        if kind != 1:
            block(address, length)
    if usable != len(pages) or limit != (max(pages) + 1) * 4096:
        raise RuntimeError("Usable RAM count/limit disagrees with Multiboot map")
    block(0, 0x100000)
    block(symbols["__kernel_start"], symbols["__kernel_end"] - symbols["__kernel_start"])
    block(info_address, 116)
    block(map_address, map_length)

    def string(address):
        if not address:
            return
        data = dump_ram(stream, address, 4096, artifacts / f"{mode}-boot-string.bin")
        end = data.find(b"\0")
        if end < 0:
            raise RuntimeError("Unterminated boot string")
        block(address, end + 1)

    if flags & 4: string(words[4])
    if flags & 0x200: string(words[16])
    if flags & 8 and words[5]:
        block(words[6], words[5] * 16)
        modules = dump_ram(stream, words[6], words[5] * 16, artifacts / f"{mode}-modules.bin")
        for start, end, name, _ in struct.iter_unpack("<4I", modules):
            block(start, end - start)
            string(name)
    if flags & 0x10: block(words[9], words[7] + words[8])
    if flags & 0x20 and words[7]:
        block(words[9], words[7] * words[8])
        sections = dump_ram(stream, words[9], words[7] * words[8], artifacts / f"{mode}-elf-sections.bin")
        for offset in range(0, len(sections), words[8]):
            address, size = struct.unpack_from("<I", sections, offset + 12)[0], struct.unpack_from("<I", sections, offset + 20)[0]
            if address: block(address, size)
    if flags & 0x80: block(words[14], words[13])
    if flags & 0x100 and words[15]:
        data = dump_ram(stream, words[15], 2, artifacts / f"{mode}-bios-config.bin")
        block(words[15], struct.unpack("<H", data)[0] + 2)
    if flags & 0x400: block(words[17], 20)
    if flags & 0x800:
        block(words[18], 512)
        block(words[19], 256)
        _, segment, offset, length = struct.unpack_from("<4H", info, 80)
        block(segment * 16 + offset, length)
    if flags & 0x1000:
        address, pitch, _, height = struct.unpack_from("<QIII", info, 88)
        block(address, pitch * height)
        if info[109] == 0:
            palette, colors = struct.unpack_from("<IH", info, 110)
            block(palette, colors * 3)
    expected = bytearray(cap // page_size // 8)
    for page in pages: expected[page // 8] |= 1 << (page % 8)
    actual = dump_ram(stream, symbols["managed"], len(expected), artifacts / f"{mode}-managed-pages.bin")
    allocated = dump_ram(stream, symbols["allocated"], len(expected), artifacts / f"{mode}-allocated-pages.bin")
    if actual != expected or managed_count != len(pages):
        raise RuntimeError("Physical allocator failed to reserve boot/kernel memory")
    directory = struct.unpack("<1024I", dump_ram(stream, directory_address, 4096,
                                                artifacts / f"{mode}-page-directory.bin"))
    table_count = (limit + (1 << 22) - 1) >> 22
    storage = re.search(r"rum_heap_ok mapped=(\d+) used=(\d+) allocations=(\d+)", serial_text)
    if not storage:
        raise RuntimeError("Missing heap/filesystem boot report")
    heap_mapped, heap_used, heap_allocations = map(int, storage.groups())
    if not 0 < heap_mapped <= 4 * 1024 * 1024 or heap_mapped % 4096:
        raise RuntimeError("Invalid heap virtual window")
    heap_index, stack_index = 256, 511
    populated = set(range(table_count)) | {heap_index, stack_index}
    if (any(entry for index, entry in enumerate(directory) if index not in populated) or
            any(directory[index] & ~0x20 & 0xFFF != 3 for index in populated)):
        raise RuntimeError("Unexpected page directory entries")
    frames = {directory_address, *(directory[index] & 0xFFFFF000 for index in populated)}
    if len(frames) != len(populated) + 1 or any(frame // 4096 not in pages for frame in frames):
        raise RuntimeError("Page tables overlap or use reserved frames")
    structure_count = len(frames)
    heap_table = struct.unpack("<1024I", dump_ram(stream, directory[heap_index] & 0xFFFFF000, 4096,
                                                 artifacts / f"{mode}-heap-table.bin"))
    heap_frames = []
    heap_dump = bytearray()
    for slot, entry in enumerate(heap_table):
        if slot >= heap_mapped // 4096:
            if entry:
                raise RuntimeError("Heap maps pages beyond its committed size")
            continue
        physical = entry & 0xFFFFF000
        if entry & ~0x60 & 0xFFF != 3 or physical in frames or physical // 4096 not in pages:
            raise RuntimeError("Heap mappings overlap, use reserved RAM, or have wrong permissions")
        frames.add(physical)
        heap_frames.append(physical)
        heap_dump.extend(dump_ram(stream, physical, 4096, artifacts / f"{mode}-heap-page-{slot}.bin"))
    owned = bytearray(len(expected))
    idle = struct.unpack("<I", dump_ram(stream, symbols["task_idle_stack_base"], 4,
                                         artifacts / f"{mode}-idle-stack-base.bin"))[0]
    emergency = struct.unpack("<I", dump_ram(stream, symbols["task_emergency_stack_base"], 4,
                                              artifacts / f"{mode}-emergency-stack-base.bin"))[0]
    # Idle uses slot zero; the emergency slot follows the 32 execution slots.
    if idle != 0x7FC01000 or emergency != 0x7FC01000 + 33 * 0x5000:
        raise RuntimeError("Invalid guarded idle/emergency stack slots")
    stack_table = struct.unpack("<1024I", dump_ram(stream, directory[stack_index] & 0xFFFFF000, 4096,
                                                   artifacts / f"{mode}-stack-table.bin"))
    if any(stack_table[((base >> 12) & 1023) - 1] for base in (idle, emergency)):
        raise RuntimeError("Idle or emergency stack guard is mapped")
    stack_frames = []
    stack_addresses = [*range(idle, idle + 16384, 4096),
                       *range(emergency, emergency + 16384, 4096)]
    for address in stack_addresses:
        entry = stack_table[(address >> 12) & 1023]
        frame = entry & 0xFFFFF000
        if entry & ~0x60 & 0xFFF != 3:
            raise RuntimeError("Idle stack is not supervisor/writable")
        if frame in frames or frame // 4096 not in pages:
            raise RuntimeError("Idle stack overlaps another owner or reserved RAM")
        frames.add(frame)
        stack_frames.append(frame)
    if any(entry for slot, entry in enumerate(stack_table)
           if entry and slot not in {(address >> 12) & 1023 for address in stack_addresses}):
        raise RuntimeError("Normal boot owns an unexpected kernel stack slot")
    for frame in frames: owned[frame // 4096 // 8] |= 1 << (frame // 4096 % 8)
    if allocated != owned or free != managed_count - len(frames):
        raise RuntimeError("Page table/heap/task stack physical frame accounting incorrect")
    # Read the tables in one contiguous span rather than hundreds of monitor calls.
    table_frames = [entry & 0xFFFFF000 for entry in directory[:table_count]]
    low, high = min(table_frames), max(table_frames) + 4096
    raw_tables = dump_ram(stream, low, high - low, artifacts / f"{mode}-page-tables.bin")
    for index, frame in enumerate(table_frames):
        table = struct.unpack_from("<1024I", raw_tables, frame - low)
        for slot, entry in enumerate(table):
            physical = (index * 1024 + slot) * 4096
            if physical == 0 or physical >= limit:
                if entry:
                    raise RuntimeError("Null guard or end of RAM is mapped")
                continue
            readonly = any(symbols[start] <= physical < symbols[end] for start, end in
                           (("__text_start", "__text_end"), ("__rodata_start", "__rodata_end")))
            expected_entry = physical | (1 if readonly else 3) | (0x10 if 0xA0000 <= physical < 0x100000 else 0)
            if entry & ~0x60 != expected_entry:
                raise RuntimeError(f"Wrong mapping/protection for {physical:#x}: {entry:#x}")
    # Independently walk real i386 heap headers.
    heap_base, offset, previous = 0x40000000, 0, 0
    live_blocks, used = {}, 0
    previous_free = False
    while offset < len(heap_dump):
        size, prev, following = struct.unpack_from("<III", heap_dump, offset)
        is_free = heap_dump[offset + 12]
        end = offset + 16 + size
        if (size % 16 or end > len(heap_dump) or prev != previous or is_free not in (0, 1) or
                following != (heap_base + end if end < len(heap_dump) else 0) or
                (is_free and previous_free)):
            raise RuntimeError("Heap headers, alignment or coalescing are inconsistent")
        if not is_free:
            live_blocks[heap_base + offset + 16] = size
            used += size
        previous, previous_free, offset = heap_base + offset, is_free, end
    if used != heap_used or len(live_blocks) != heap_allocations:
        raise RuntimeError("Heap accounting disagrees with its live blocks")

    report = {"usable_pages": usable, "managed_pages": managed_count, "free_pages": free,
              "identity_limit": limit, "page_table_frames": structure_count,
              "heap_pages": len(heap_frames), "idle_stack_pages": 4,
              "emergency_stack_pages": len(stack_frames) - 4,
              "heap_used_bytes": used}
    (artifacts / f"{mode}-memory.json").write_text(json.dumps(report, indent=2) + "\n")


def user_address_space_test(stream, symbols, artifacts, mode, serial_text):
    """Walk the live page tables and physical ledger left by the kernel fixture."""
    if "rum_user_memory_ok" not in serial_text or "rum_paging_spaces_ok" not in serial_text:
        raise RuntimeError("Missing user-address-space kernel checks")

    def symbol_bytes(name, length):
        return dump_ram(stream, symbols[name], length, artifacts / f"{mode}-{name}.bin")

    ready = struct.unpack("<I", symbol_bytes("paging_user_test_ready", 4))[0]
    directories = struct.unpack("<2I", symbol_bytes("paging_user_test_directories", 8))
    program = struct.unpack("<I", symbol_bytes("paging_user_test_program", 4))[0]
    stack = struct.unpack("<I", symbol_bytes("paging_user_test_stack", 4))[0]
    stats = struct.unpack("<7I", symbol_bytes("paging_user_test_stats", 28))
    physical_stats = struct.unpack("<4I", symbol_bytes("paging_user_test_physical", 16))
    spaces, directory_pages, shared_pages, kernel_cr3, active_cr3, private_pages, user_pages = stats
    usable, managed_count, free_count, limit = physical_stats
    if (ready != 1 or spaces != 3 or directory_pages != 3 or private_pages != 6 or
            user_pages != 36 or active_cr3 != kernel_cr3 or
            len(set((*directories, kernel_cr3))) != 3):
        raise RuntimeError(f"Bad exported user-space ownership state: {stats}, {directories}")
    registers = qmp_command(stream, "human-monitor-command", {"command-line": "info registers"})
    hardware_cr3 = re.search(r"\bCR3=([0-9a-fA-F]+)", registers)
    if not hardware_cr3 or int(hardware_cr3[1], 16) != kernel_cr3:
        raise RuntimeError("User-space fixture did not return to the kernel CR3")

    bitmap_bytes = (1 << 30) // 4096 // 8
    managed = dump_ram(stream, symbols["managed"], bitmap_bytes,
                       artifacts / f"{mode}-user-managed.bin")
    allocated = dump_ram(stream, symbols["allocated"], bitmap_bytes,
                         artifacts / f"{mode}-user-allocated.bin")

    def bitmap_has(bitmap, frame):
        page = frame // 4096
        return frame % 4096 == 0 and page < len(bitmap) * 8 and bool(bitmap[page // 8] & (1 << (page % 8)))

    owners = {}

    def claim(frame, owner):
        if frame >= limit or not bitmap_has(managed, frame):
            raise RuntimeError(f"{owner} uses unmanaged frame {frame:#x}")
        if frame in owners:
            raise RuntimeError(f"Physical frame {frame:#x} is owned by both {owners[frame]} and {owner}")
        owners[frame] = owner

    def read_pages(frames, label):
        frames = sorted(set(frames))
        result = {}
        start = index = 0
        while start < len(frames):
            end = start + 1
            while end < len(frames) and frames[end] == frames[end - 1] + 4096:
                end += 1
            first, count = frames[start], end - start
            raw = dump_ram(stream, first, count * 4096,
                           artifacts / f"{mode}-{label}-{index}.bin")
            for offset, frame in enumerate(frames[start:end]):
                result[frame] = raw[offset * 4096:(offset + 1) * 4096]
            start, index = end, index + 1
        return result

    directories_data = read_pages((kernel_cr3, *directories), "user-directories")
    kernel = struct.unpack("<1024I", directories_data[kernel_cr3])
    if any(kernel[512:]):
        raise RuntimeError("Kernel directory contains a private/user mapping")
    shared_indices = [index for index, entry in enumerate(kernel[:512]) if entry & 1]
    if len(shared_indices) != shared_pages:
        raise RuntimeError("Shared table statistics disagree with the kernel directory")
    claim(kernel_cr3, "kernel directory")
    for number, frame in enumerate(directories):
        claim(frame, f"user directory {number}")

    shared_frames = []
    for index in shared_indices:
        entry = kernel[index]
        if entry & ~0x60 & 0xFFF != 3:
            raise RuntimeError(f"Kernel PDE {index} is not supervisor/writable: {entry:#x}")
        frame = entry & 0xFFFFF000
        claim(frame, f"shared table {index}")
        shared_frames.append(frame)
    shared_data = read_pages(shared_frames, "user-shared-tables")
    shared_tables = {}
    for index, frame in zip(shared_indices, shared_frames):
        table = struct.unpack("<1024I", shared_data[frame])
        if any(entry & 5 == 5 for entry in table):
            raise RuntimeError(f"Shared kernel table {index} exposes user-accessible pages")
        shared_tables[index] = table
    if not shared_tables.get(0) or shared_tables[0][0]:
        raise RuntimeError("Page zero is mapped in the shared kernel half")

    expected_addresses = {program, program + 4096, *(stack + offset for offset in range(0, 65536, 4096))}
    expected_indices = {address >> 22 for address in expected_addresses}
    mappings = []
    private_table_frames = []
    for number, directory_frame in enumerate(directories):
        entries = struct.unpack("<1024I", directories_data[directory_frame])
        for index in range(512):
            if (entries[index] & ~0x60) != (kernel[index] & ~0x60):
                raise RuntimeError(f"User directory {number} does not borrow kernel PDE {index}")
        populated = {index for index, entry in enumerate(entries[512:768], 512) if entry}
        if populated != expected_indices or any(entries[768:]):
            raise RuntimeError(f"Unexpected private PDEs in user directory {number}: {populated}")
        tables = {}
        for index in sorted(populated):
            entry = entries[index]
            if entry & ~0x60 & 0xFFF != 7:
                raise RuntimeError(f"Private PDE {index} has wrong permissions: {entry:#x}")
            frame = entry & 0xFFFFF000
            claim(frame, f"user {number} table {index}")
            private_table_frames.append(frame)
            tables[index] = frame
        mappings.append((entries, tables))

    if len(private_table_frames) != private_pages:
        raise RuntimeError("Private page-table statistics disagree with the live directories")
    private_data = read_pages(private_table_frames, "user-private-tables")
    virtual_maps = []
    user_frames = []
    for number, (_, tables) in enumerate(mappings):
        virtual_map = {}
        for index, frame in tables.items():
            table = struct.unpack("<1024I", private_data[frame])
            for slot, entry in enumerate(table):
                address = (index << 22) | (slot << 12)
                if address not in expected_addresses:
                    if entry:
                        raise RuntimeError(f"Unexpected user PTE at {address:#x} in space {number}")
                    continue
                if entry & ~0x60 & 0xFFF != 7:
                    raise RuntimeError(f"User PTE at {address:#x} has wrong permissions: {entry:#x}")
                physical = entry & 0xFFFFF000
                claim(physical, f"user {number} data {address:#x}")
                user_frames.append(physical)
                virtual_map[address] = physical
        if set(virtual_map) != expected_addresses:
            raise RuntimeError(f"User space {number} is missing expected private pages")
        virtual_maps.append(virtual_map)
    if len(user_frames) != user_pages or any(virtual_maps[0][address] == virtual_maps[1][address]
                                             for address in expected_addresses):
        raise RuntimeError("Same-address user mappings share frames or disagree with statistics")

    heap_mapped = struct.unpack("<I", dump_ram(stream, symbols["heap_mapped"], 4,
                                                artifacts / f"{mode}-user-heap-size.bin"))[0]
    if not heap_mapped or heap_mapped % 4096 or heap_mapped > 4 * 1024 * 1024 or 256 not in shared_tables:
        raise RuntimeError("Invalid heap mapping in user-space fixture")
    heap_table = shared_tables[256]
    heap_pages = heap_mapped // 4096
    for slot, entry in enumerate(heap_table):
        if slot >= heap_pages:
            if entry:
                raise RuntimeError("Heap table maps beyond committed heap pages")
            continue
        if entry & ~0x60 & 0xFFF != 3:
            raise RuntimeError(f"Heap PTE {slot} is not supervisor/writable")
        claim(entry & 0xFFFFF000, f"heap data {slot}")

    claimed = bytearray(bitmap_bytes)
    for frame in owners:
        page = frame // 4096
        claimed[page // 8] |= 1 << (page % 8)
    if allocated != claimed or free_count != managed_count - len(owners):
        raise RuntimeError("User spaces leaked, aliased, or omitted an allocated physical frame")
    if managed_count != sum(byte.bit_count() for byte in managed) or usable < managed_count:
        raise RuntimeError("Exported PMM statistics disagree with its managed bitmap")

    user_data = read_pages(user_frames, "user-data")

    def user_bytes(space, address, pages):
        return b"".join(user_data[virtual_maps[space][address + offset * 4096]]
                        for offset in range(pages))

    first_program = bytearray(8192)
    first_program[64:68] = b"rum!"
    cross_offset = 4096 - 17
    first_program[cross_offset:cross_offset + 96] = bytes(range(1, 97))
    first_program[4094:4101] = b"island\0"
    second_program = bytearray(8192)
    second_program[cross_offset:cross_offset + 96] = b"\xA5" * 96
    first_stack = bytearray(65536)
    first_stack[-1] = 0x5A
    if (user_bytes(0, program, 2) != first_program or
            user_bytes(1, program, 2) != second_program or
            user_bytes(0, stack, 16) != first_stack or
            any(user_bytes(1, stack, 16))):
        raise RuntimeError("User data isolation, zero-fill, padding, or stack contents are incorrect")

    report = {"spaces": spaces, "shared_table_pages": shared_pages,
              "private_table_pages": private_pages, "user_pages": user_pages,
              "heap_pages": heap_pages, "owned_physical_pages": len(owners),
              "free_physical_pages": free_count,
              "program_address": f"{program:#010x}", "stack_address": f"{stack:#010x}"}
    (artifacts / f"{mode}-user-address-spaces.json").write_text(json.dumps(report, indent=2) + "\n")


def cpu_tables_test(stream, symbols, artifacts, mode, live=False, user_abi=False, double_fault=False):
    registers = qmp_command(stream, "human-monitor-command", {"command-line": "info registers"})
    (artifacts / f"{mode}-cpu.txt").write_text(registers)
    for name, expected_base, expected_limit in (("GDT", symbols["rum_gdt"], 87),
                                               ("IDT", symbols["idt"], 2047)):
        match = re.search(rf"\b{name}=\s*([0-9a-fA-F]+)\s+([0-9a-fA-F]+)", registers)
        if not match or tuple(int(value, 16) for value in match.groups()) != (expected_base, expected_limit):
            raise RuntimeError(f"Wrong {name}:\n{registers}")
    for name, selector in (("CS", 8), ("DS", 16), ("ES", 16), ("SS", 16), ("FS", 16), ("GS", 16)):
        match = re.search(rf"\b{name}\s*=\s*([0-9a-fA-F]+)", registers)
        if not match or int(match[1], 16) != selector:
            raise RuntimeError(f"Wrong {name} selector: {registers}")
    flags = re.search(r"\bEFL=([0-9a-fA-F]+)", registers)
    if not flags or int(flags[1], 16) & 0x400 or bool(int(flags[1], 16) & 0x200) != live:
        raise RuntimeError("Wrong CPU interrupt/direction flags")
    cr0 = re.search(r"\bCR0=([0-9a-fA-F]+)", registers)
    cr4 = re.search(r"\bCR4=([0-9a-fA-F]+)", registers)
    if not cr0 or not cr4 or int(cr0[1], 16) & 0xE != 0xE or int(cr4[1], 16) & 0x40600:
        raise RuntimeError("Integer-only CPU policy is not enforced")
    gdt = dump_ram(stream, symbols["rum_gdt"], 88, artifacts / f"{mode}-gdt.bin")
    if gdt[:40] != struct.pack("<QQQQQ", 0, 0x00CF9B000000FFFF, 0x00CF93000000FFFF,
                              0x00CFFB000000FFFF, 0x00CFF3000000FFFF):
        raise RuntimeError("Unexpected GDT descriptors")
    base = symbols["rum_tss"]
    expected_tss = struct.pack("<HHBBBB", 103, base & 0xFFFF, (base >> 16) & 0xFF,
                               0x8B, 0, base >> 24)
    double_base = symbols["rum_double_fault_tss"]
    expected_double = struct.pack("<HHBBBB", 103, double_base & 0xFFFF, (double_base >> 16) & 0xFF,
                                  0x8B if double_fault else 0x89, 0, double_base >> 24)
    if gdt[40:48] != expected_tss or gdt[48:56] != expected_double:
        raise RuntimeError("Wrong TSS descriptor or missing hardware busy flag")
    for slot in range(4):
        address = 0xC0000000 - (slot + 1) * 0x12000
        tls = struct.pack("<HHBBBB", 4095, address & 65535, address >> 16 & 255, 0xF3, 0x40, address >> 24)
        if gdt[56 + slot * 8:64 + slot * 8] != tls:
            raise RuntimeError(f"Invalid TLS descriptor for slot {slot}")
    task_register = re.search(r"\bTR\s*=\s*([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)", registers)
    expected_register = (0x30, double_base, 103) if double_fault else (0x28, base, 103)
    if not task_register or tuple(int(value, 16) for value in task_register.groups()) != expected_register:
        raise RuntimeError(f"Wrong task register: {registers}")
    tss = dump_ram(stream, base, 104, artifacts / f"{mode}-tss.bin")
    stack_top = symbols.get("cpu_test_stack_top", symbols["__boot_stack_top"])
    current_top = struct.unpack("<I", dump_ram(stream, symbols["task_current_stack_top"], 4,
                                                artifacts / f"{mode}-current-stack-top.bin"))[0]
    if current_top:
        stack_top = current_top
        if live:
            idle_base = struct.unpack("<I", dump_ram(stream, symbols["task_idle_stack_base"], 4,
                                                       artifacts / f"{mode}-idle-base.bin"))[0]
            if stack_top not in (symbols["__boot_stack_top"], idle_base + 16384):
                raise RuntimeError("Normal boot is on an unowned kernel stack")
            esp = re.search(r"\bESP=([0-9a-fA-F]+)", registers)
            if not esp or not stack_top - 16384 <= int(esp[1], 16) < stack_top:
                raise RuntimeError("CPU ESP is outside the current task's stack")
    if (struct.unpack_from("<I", tss, 4)[0] != stack_top
            or struct.unpack_from("<H", tss, 8)[0] != 0x10
            or struct.unpack_from("<H", tss, 102)[0] != 104):
        raise RuntimeError("Wrong TSS kernel stack or user I/O policy")
    idt = dump_ram(stream, symbols["idt"], 2048, artifacts / f"{mode}-idt.bin")
    for vector in range(48):
        low, selector, reserved, attributes, high = struct.unpack_from("<HHBBH", idt, vector * 8)
        if vector == 8:
            if (low, selector, reserved, attributes, high) != (0, 0x30, 0, 0x85, 0):
                raise RuntimeError("Wrong double-fault task gate")
            continue
        target = f"exception_{vector}" if vector < 32 else f"irq_{vector - 32}"
        if ((high << 16 | low) != symbols[target]
                or (selector, reserved, attributes) != (8, 0, 0x8E)):
            raise RuntimeError(f"Wrong IDT gate {vector}")
    low, selector, reserved, attributes, high = struct.unpack_from("<HHBBH", idt, 128 * 8)
    syscall_target = symbols["abi_test_syscall"] if user_abi else symbols["syscall_entry"]
    if ((high << 16 | low) != syscall_target or
            (selector, reserved, attributes) != (8, 0, 0xEE)):
        raise RuntimeError("Wrong ring-3 syscall gate")
    if any(idt[48 * 8:128 * 8]) or any(idt[129 * 8:]):
        raise RuntimeError("Unexpected IDT gates above the PIC range")
    return registers


def user_abi_memory_test(stream, symbols, artifacts, mode, registers, project, case):
    controls = {name: int(value, 16) for name, value in re.findall(r"\b(CR[034])=([0-9a-fA-F]+)", registers)}
    if controls.get("CR3") != symbols["abi_directory"] or controls.get("CR0", 0) & 0x80010000 != 0x80010000:
        raise RuntimeError("Wrong fixture user paging controls")
    directory = struct.unpack("<1024I", dump_ram(stream, symbols["abi_directory"], 4096,
                                                 artifacts / f"{mode}-directory.bin"))
    expected = {0: symbols["abi_kernel_table"] | 3, 512: symbols["abi_program_table"] | 7,
                767: symbols["abi_stack_table"] | 7}
    if any(entry & ~0x60 != expected.get(i, 0) for i, entry in enumerate(directory)):
        raise RuntimeError("Wrong fixture kernel/user directory separation")
    kernel = struct.unpack("<1024I", dump_ram(stream, symbols["abi_kernel_table"], 4096,
                                              artifacts / f"{mode}-kernel-table.bin"))
    if any(entry & ~0x60 != (i * 4096 | 3 if i else 0) for i, entry in enumerate(kernel)):
        raise RuntimeError("Fixture kernel mapping exposes user access or page zero")
    program = struct.unpack("<1024I", dump_ram(stream, symbols["abi_program_table"], 4096,
                                               artifacts / f"{mode}-program-table.bin"))
    stack = struct.unpack("<1024I", dump_ram(stream, symbols["abi_stack_table"], 4096,
                                             artifacts / f"{mode}-stack-table.bin"))
    if any(entry & ~0x60 != (symbols["abi_stack_pages"] + (i - 1008) * 4096 | 7 if i >= 1008 else 0)
           for i, entry in enumerate(stack)):
        raise RuntimeError("Wrong fixture stack pages or missing guard")
    image = (project / ("build/user/system/hello.elf" if case == "hello" else "build/tests/user/abi-probe.elf")).read_bytes()
    phoff, phnum = struct.unpack_from("<I", image, 28)[0], struct.unpack_from("<H", image, 44)[0]
    mappings = {}
    for i in range(phnum):
        kind, offset, address, _, files, memory, flags, _ = struct.unpack_from("<8I", image, phoff + 32 * i)
        if kind != 1 or not memory:
            continue
        start = (address - 0x80000000) // 4096
        end = (address - 0x80000000 + memory + 4095) // 4096
        for slot in range(start, end):
            mappings[slot] = symbols["abi_program_pages"] + slot * 4096 | (7 if flags & 2 else 5)
        if not flags & 2:
            loaded = dump_ram(stream, symbols["abi_program_pages"] + address - 0x80000000, files,
                              artifacts / f"{mode}-segment-{i}.bin")
            if loaded != image[offset:offset + files]:
                raise RuntimeError("Executed user code/constants differ from separate ELF asset")
    if any(entry & ~0x60 != mappings.get(i, 0) for i, entry in enumerate(program)):
        raise RuntimeError("Wrong fixture user segment permissions or frames")


def timer_test(stream, symbols, artifacts, mode):
    def count():
        raw = dump_ram(stream, symbols["ticks"], 4, artifacts / f"{mode}-ticks.bin")
        return struct.unpack("<I", raw)[0]
    first = count()
    qmp_command(stream, "cont")
    time.sleep(0.35)
    qmp_command(stream, "stop")
    second = count()
    if not 2 <= ((second - first) & 0xFFFFFFFF) < 200:
        raise RuntimeError(f"PIT interrupts stopped or ran too fast: {first} -> {second}")


def stop_at_idle(stream):
    # Sample the idle loop, rather than a transient CLI region or an ISR.
    for _ in range(20):
        qmp_command(stream, "stop")
        registers = qmp_command(stream, "human-monitor-command", {"command-line": "info registers"})
        if "HLT=1" in registers:
            return
        qmp_command(stream, "cont")
        time.sleep(0.02)
    raise RuntimeError("Kernel did not reach interrupt-enabled HLT")


def guest_keyboard(stream, serial):
    def send(*keys):
        # Deliver real PS/2 key transitions with explicit releases. send-key's
        # asynchronous release timer required a 70 ms sleep per character and
        # could overlap modifiers; this request finishes with all keys up.
        events = [{"type": "key", "data": {
            "down": down, "key": {"type": "qcode", "data": key}}}
            for down, sequence in ((True, keys), (False, reversed(keys)))
            for key in sequence]
        qmp_command(stream, "input-send-event", {"events": events})
        # Let the guest drain the small emulated i8042 FIFO between requests;
        # modifier releases are explicit, so no key-hold timer is needed.
        time.sleep(0.005)

    def expect(suffix):
        deadline = time.monotonic() + 3
        while not serial.read_bytes().endswith(suffix.encode()):
            if time.monotonic() > deadline:
                raise RuntimeError(f"PS/2 echo mismatch: expected {suffix!r}, got {serial.read_bytes()[-200:]!r}")
            time.sleep(0.02)

    def type_text(text):
        special = {" ": "spc", "\n": "ret", "\t": "tab", "\b": "backspace", ".": "dot", "/": "slash", "-": "minus",
                   "'": "apostrophe", "\\": "backslash", ";": "semicolon", "=": "equal", ",": "comma"}
        for character in text:
            if character in special:
                send(special[character])
            elif character == "!":
                send("shift", "1")
            elif character == "_":
                send("shift", "minus")
            elif character in "<>|":
                send("shift", {"<": "comma", ">": "dot", "|": "backslash"}[character])
            elif character in "&%":
                send("shift", {"&": "7", "%": "5"}[character])
            elif character == '"':
                send("shift", "apostrophe")
            elif "A" <= character <= "Z":
                send("shift", character.lower())
            elif "a" <= character <= "z" or character.isdigit():
                send(character)
            else:
                raise ValueError(f"Unsupported test input {character!r}")
    return send, expect, type_text


def keyboard_test(stream, symbols, artifacts, mode, serial):
    qmp_command(stream, "cont")
    send, expect, _ = guest_keyboard(stream, serial)

    send("backspace")  # Cannot erase the prompt at the start of a line.
    expect("rum_boot_ok\r\n")
    for key in ("r", "u", "m"):
        send(key)
    expect("rum")
    send("shift", "a")
    send("shift_r", "1")
    send("caps_lock")
    send("b")
    send("shift", "c")
    send("caps_lock")
    send("x")
    send("backspace")
    send("d")
    expect("rumA!Bcx\b \bd")
    # Navigation, Print Screen, Pause and Ctrl/Alt must not leak text or shifts.
    for keys in (("up",), ("print",), ("pause",), ("ctrl", "a"), ("alt", "b")):
        send(*keys)
    send("e")
    send("tab")
    send("f")
    expect("rumA!Bcx\b \bde    f")
    send("ret")
    for key in ("r", "u", "m"):
        send(key)
    send("spc")
    for key in ("i", "s", "spc", "a", "l", "i", "v", "e"):
        send(key)
    send("shift", "1")
    expect("\r\n> rum is alive!")
    stop_at_idle(stream)
    memory = dump_ram(stream, 0xB8000, 4000, artifacts / f"{mode}-keyboard-vga.bin")
    screen = "\n".join(memory[y*160:(y+1)*160:2].decode("ascii") for y in range(25))
    for text in ("> rumA!Bcde    f", "> rum is alive!", "uptime:"):
        if text not in screen:
            raise RuntimeError(f"Missing edited keyboard text {text!r}:\n{screen}")
    qmp_command(stream, "screendump", {"filename": str(artifacts / f"{mode}-keyboard.ppm")})
    # Exercise scrolling and repeated EOIs with empty command lines.
    qmp_command(stream, "cont")
    for _ in range(28):
        send("ret")
    send("o")
    send("k")
    expect("\r\n> ok")
    stop_at_idle(stream)
    memory = dump_ram(stream, 0xB8000, 4000, artifacts / f"{mode}-scroll-vga.bin")
    if b"> ok" not in memory[:24*160:2] or not memory[24*160::2].startswith(b"uptime: "):
        raise RuntimeError("Keyboard scrolling damaged the prompt or timer status row")
    counts = struct.unpack("<16I", dump_ram(stream, symbols["irq_counts"], 64,
                                          artifacts / f"{mode}-irq-counts.bin"))
    # PIT progress is measured separately in timer_test; typing no longer
    # imposes a minimum one-second duration on this keyboard scenario.
    if counts[0] < 2 or counts[1] < 50 or any(counts[2:]):
        raise RuntimeError(f"Unexpected hardware IRQ delivery: {counts}")
    dropped = struct.unpack("<I", dump_ram(stream, symbols["dropped"], 4,
                                         artifacts / f"{mode}-keyboard-dropped.bin"))[0]
    if dropped:
        raise RuntimeError(f"Keyboard dropped {dropped} characters")
    pic = qmp_command(stream, "human-monitor-command", {"command-line": "info pic"})
    (artifacts / f"{mode}-pic.txt").write_text(pic)
    if not re.search(r"pic0:.*imr=fc", pic) or not re.search(r"pic1:.*imr=ff", pic):
        raise RuntimeError(f"Unexpected PIC interrupt masks: {pic}")
    timer_test(stream, symbols, artifacts, mode)  # Timer still runs after keyboard traffic.


def recovery_console_test(stream, serial):
    qmp_command(stream, "cont")
    _, expect, type_text = guest_keyboard(stream, serial)
    type_text("\necho recovery works\n"); expect("\r\nrecovery works\r\n> ")
    type_text("about\n"); expect("A small operating system for 32-bit x86.\r\n> ")
    type_text("ls\n"); expect("ls: unavailable filesystem.\r\n> ")
    type_text("diag\n"); expect("> ")


def paging_fault_test(symbols, case, serial_text, registers):
    if case in ("null", "text", "rodata") and "rum_paging_fault_space_ok" not in serial_text:
        raise RuntimeError("Protected-page fault did not run under a child CR3")
    fields = {name: int(value, 16) for name, value in re.findall(r"\b([a-z0-9]+)=0x([0-9a-f]{8})", serial_text)}
    error, address, instruction = PAGING_FAULTS[case]
    if isinstance(address, str): address = symbols[address]
    for name, expected in (("vector", 14), ("error", error), ("cr2", address), ("eip", symbols[instruction])):
        if fields.get(name) != expected:
            raise RuntimeError(f"Production paging fault has incorrect {name}: {fields.get(name)}, expected {expected:#x}")
    cr0 = re.search(r"\bCR0=([0-9a-fA-F]+)", registers)
    if not cr0 or int(cr0[1], 16) & 0x80010000 != 0x80010000:
        raise RuntimeError("Production paging fault lost PG/WP")
    eip = re.search(r"\bEIP=([0-9a-fA-F]+)", registers)
    if not eip or not symbols["cpu_halt"] <= int(eip[1], 16) < symbols["cpu_halt"] + 4:
        raise RuntimeError("Paging fault did not halt")


def fault_report_test(stream, symbols, artifacts, mode, fault, serial_text, screen, registers):
    fields = {name: int(value, 16) for name, value in re.findall(r"\b([a-z0-9]+)=0x([0-9a-f]{8})", serial_text)}
    vector, error, _ = FAULT_CASES[fault]
    expected = {"vector": vector, "error": error, "eip": symbols[f"fault_{fault}_instruction"],
                "cs": 8, "ds": 16, "es": 16, "fs": 16, "gs": 16,
                "eax": 0x11223344, "ebx": 0x55667788, "ecx": 0x99AABBCC, "edx": 0xDDEEFF00,
                "esi": 0x13579BDF, "edi": 0x2468ACE0, "ebp": 0x0BADF00D}
    if fault == "de":
        expected.update(ecx=0, edx=0)
    if fault == "gp":
        expected["eax"] = 0x11220030
    if fault == "pf":
        expected["cr2"] = 0x400000
        if "page not present, read, supervisor" not in screen:
            raise RuntimeError("Missing page fault explanation")
    saved = dump_ram(stream, symbols["fault_expected_esp"], 4, artifacts / f"{mode}-stack.bin")
    expected["esp"] = struct.unpack("<I", saved)[0]
    for name, value in expected.items():
        if fields.get(name) != value or f"{name}=0x{value:08x}" not in screen:
            raise RuntimeError(f"Wrong panic field {name}: expected {value:#x}, got {fields.get(name)}")
    if "eflags" not in fields or bool(fields["eflags"] & 0x400) != (fault == "ud"):
        raise RuntimeError("Interrupted direction flag was not preserved")
    eip = re.search(r"\bEIP=([0-9a-fA-F]+)", registers)
    if not eip or not symbols["cpu_halt"] <= int(eip[1], 16) < symbols["cpu_halt"] + 4:
        raise RuntimeError("Fault did not reach cpu_halt")


def panic_diagnostics_test(stream, symbols, artifacts, mode, serial_text, registers, owned=False):
    fields = {name: int(value, 16) for name, value in
              re.findall(r"\bdiag_([a-z0-9]+)=0x([0-9a-f]{8})", serial_text)}
    controls = {name: int(value, 16) for name, value in re.findall(r"\b(CR[03])=([0-9a-fA-F]+)", registers)}
    tss = dump_ram(stream, symbols["rum_tss"], 104, artifacts / f"{mode}-panic-tss.bin")
    if fields.get("cr3") != controls.get("CR3") or fields.get("esp0") != struct.unpack_from("<I", tss, 4)[0]:
        raise RuntimeError("Panic diagnostics disagree with hardware CR3/TSS")
    if not owned:
        return
    raw = dump_ram(stream, symbols["task_fault_expected"], 48, artifacts / f"{mode}-expected-owners.bin")
    names = ("task", "cr3", "esp0", "base", "top", "free", "managed", "dirs", "tables", "stacks", "heapalloc", "heapused")
    expected = dict(zip(names, struct.unpack("<12I", raw)))
    for name, value in expected.items():
        if fields.get(name) != value:
            raise RuntimeError(f"Panic changed owned resource {name}: {fields.get(name)} != {value}")
    if not expected["base"] <= fields["kesp"] < expected["top"] or \
            expected["top"] != expected["esp0"] or expected["top"] - expected["base"] != 16384 or \
            fields["recordcr3"] != fields["cr3"] or fields["activecr3"] != fields["cr3"]:
        raise RuntimeError("Worker panic lost the active stack, task record or registered CR3")
    for name, value in {"task": 3, "live": 3, "stacks": 8, "emergencystacks": 4,
                        "owneddirs": 1, "dirs": 2,
                        "created": 1, "exited": 0, "reaped": 0, "switches": 1}.items():
        if fields.get(name) != value:
            raise RuntimeError(f"Unexpected worker ownership/lifecycle {name}: {fields.get(name)}")
    for name, value in {"kind": 0, "state": 2, "termination": 0, "cancel": 0,
                        "ownsspace": 1, "ownsstack": 1, "ownerstackpages": 4,
                        "ownerdirectorypages": 1, "ownerusertables": 0,
                        "owneruserpages": 0}.items():
        if fields.get(name) != value:
            raise RuntimeError(f"Missing current-task ownership field {name}: {fields.get(name)}")
    allocated = dump_ram(stream, symbols["allocated"], 32768, artifacts / f"{mode}-panic-allocated.bin")
    managed = dump_ram(stream, symbols["managed"], 32768, artifacts / f"{mode}-panic-managed.bin")
    kernel_cr3 = fields["kernelcr3"]
    directory = struct.unpack("<1024I", dump_ram(stream, fields["cr3"], 4096, artifacts / f"{mode}-worker-directory.bin"))
    kernel = struct.unpack("<1024I", dump_ram(stream, kernel_cr3, 4096, artifacts / f"{mode}-kernel-directory.bin"))
    if fields["cr3"] == kernel_cr3 or any(directory[512:]) or any(kernel[512:]) or \
            any((left & ~0x60) != (right & ~0x60) for left, right in zip(directory, kernel)):
        raise RuntimeError("Worker directory lost private ownership or shared supervisor mappings")
    tables = {entry & 0xFFFFF000 for entry in kernel if entry & 1}
    if len(tables) != fields["tables"] or any(entry & ~0x60 & 0xFFF != 3 for entry in kernel if entry & 1):
        raise RuntimeError("Shared table count/permissions disagree with diagnostics")
    frames = {fields["cr3"], kernel_cr3, *tables}
    if len(frames) != len(tables) + 2:
        raise RuntimeError("Private/shared page structures overlap")
    heap = struct.unpack("<1024I", dump_ram(stream, kernel[256] & 0xFFFFF000, 4096,
                                           artifacts / f"{mode}-panic-heap-table.bin"))
    heap_frames = [entry & 0xFFFFF000 for entry in heap if entry & 1]
    if any(entry & ~0x60 & 0xFFF != 3 for entry in heap if entry & 1):
        raise RuntimeError("Panic heap mappings lost supervisor/write permissions")
    idle = struct.unpack("<I", dump_ram(stream, symbols["task_idle_stack_base"], 4,
                                        artifacts / f"{mode}-panic-idle-stack.bin"))[0]
    emergency = struct.unpack("<I", dump_ram(stream, symbols["task_emergency_stack_base"], 4,
                                              artifacts / f"{mode}-panic-emergency-stack.bin"))[0]
    stack_table = struct.unpack("<1024I", dump_ram(stream, directory[511] & 0xFFFFF000, 4096,
                                                   artifacts / f"{mode}-panic-stack-table.bin"))
    stack_virtual = [*range(idle, idle + 16384, 4096),
                     *range(emergency, emergency + 16384, 4096),
                     *range(expected["base"], expected["top"], 4096)]
    if any(stack_table[((base >> 12) & 1023) - 1]
           for base in (idle, emergency, expected["base"])):
        raise RuntimeError("Panic stack guard is mapped")
    stack_frames = []
    for address in stack_virtual:
        entry = stack_table[(address >> 12) & 1023]
        if entry & ~0x60 & 0xFFF != 3:
            raise RuntimeError("Panic stack mapping is not supervisor/writable")
        stack_frames.append(entry & 0xFFFFF000)
    private = [*heap_frames, *stack_frames]
    for frame in private:
        if frame in frames:
            raise RuntimeError("Panic owners overlap")
        frames.add(frame)
    claimed = bytearray(32768)
    for frame in frames:
        page = frame // 4096
        if frame % 4096 or not managed[page // 8] & (1 << (page % 8)):
            raise RuntimeError("Panic owner uses an unmanaged/unaligned frame")
        claimed[page // 8] |= 1 << (page % 8)
    if allocated != claimed or fields["free"] != fields["managed"] - len(frames):
        raise RuntimeError("Panic physical ledger leaked or freed an owned frame")
    # Inspect real PTEs under the worker's CR3, including mutable CPU storage
    # and protected kernel sections. All these resources stay supervisor-only.
    protected = [(address, True) for address in frames]
    protected += [(symbols[name], True) for name in ("rum_gdt", "rum_tss", "idt", "__boot_stack_bottom")]
    protected += [(symbols[name], False) for name in ("__text_start", "__rodata_start")]
    cached = {}
    for address, writable in protected:
        index = address >> 22
        if index not in cached:
            cached[index] = struct.unpack("<1024I", dump_ram(stream, directory[index] & 0xFFFFF000, 4096,
                                                           artifacts / f"{mode}-identity-table-{index}.bin"))
        entry = cached[index][(address >> 12) & 1023]
        if entry & ~0x60 != (address & 0xFFFFF000) | (3 if writable else 1):
            raise RuntimeError(f"Worker resource mapping has incorrect permissions: {address:#x}, {entry:#x}")
    (artifacts / f"{mode}-panic-ownership.json").write_text(json.dumps(fields, indent=2) + "\n")


def double_fault_test(stream, symbols, artifacts, mode, serial_text, registers):
    if "rum_double_fault_test_ready" not in serial_text or "rum_double_fault_entry" not in serial_text:
        raise RuntimeError("Guarded stack overflow did not reach the double-fault task")
    fields = {name: int(value, 16) for name, value in
              re.findall(r"\b(?:diag_)?([a-z0-9]+)=0x([0-9a-f]{8})", serial_text)}
    raw = dump_ram(stream, symbols["task_double_fault_expected"], 40,
                   artifacts / f"{mode}-expected.bin")
    names = ("task", "slot", "base", "top", "emergency", "kernelcr3",
             "workercr3", "free", "stacks", "emergencystacks")
    expected = dict(zip(names, struct.unpack("<10I", raw)))
    for name, value in {"vector": 8, "error": 0, "eip": symbols["task_stack_fault_instruction"],
                        "esp": expected["base"], "task": expected["task"],
                        "recordcr3": expected["workercr3"], "activecr3": expected["workercr3"],
                        "kernelcr3": expected["kernelcr3"], "stacks": expected["stacks"],
                        "emergencystacks": expected["emergencystacks"]}.items():
        if fields.get(name) != value:
            raise RuntimeError(f"Double-fault report has wrong {name}: {fields.get(name)} != {value}")
    if fields.get("cr3") != expected["kernelcr3"] or not expected["emergency"] <= fields.get("kesp", 0) < expected["emergency"] + 16384:
        raise RuntimeError("Double fault did not run on the emergency stack and kernel CR3")

    controls = {name: int(value, 16) for name, value in re.findall(r"\b(CR[03])=([0-9a-fA-F]+)", registers)}
    esp = re.search(r"\bESP=([0-9a-fA-F]+)", registers)
    eip = re.search(r"\bEIP=([0-9a-fA-F]+)", registers)
    if (controls.get("CR3") != expected["kernelcr3"] or not esp or
            not expected["emergency"] <= int(esp[1], 16) < expected["emergency"] + 16384 or
            not eip or not symbols["cpu_halt"] <= int(eip[1], 16) < symbols["cpu_halt"] + 4):
        raise RuntimeError("Hardware did not halt on the double-fault emergency context")
    tss = dump_ram(stream, symbols["rum_tss"], 104, artifacts / f"{mode}-saved-tss.bin")
    saved_cr3, saved_eip, saved_esp = (struct.unpack_from("<I", tss, offset)[0]
                                      for offset in (28, 32, 56))
    if (saved_cr3, saved_eip, saved_esp) != (expected["workercr3"],
                                             symbols["task_stack_fault_instruction"], expected["base"]):
        raise RuntimeError("Hardware TSS did not preserve the failed worker context")

    directory = struct.unpack("<1024I", dump_ram(stream, expected["kernelcr3"], 4096,
                                                  artifacts / f"{mode}-kernel-directory.bin"))
    table = struct.unpack("<1024I", dump_ram(stream, directory[511] & 0xFFFFF000, 4096,
                                              artifacts / f"{mode}-stack-table.bin"))
    for base in (0x7FC01000, expected["base"], expected["emergency"]):
        if table[((base >> 12) & 1023) - 1]:
            raise RuntimeError("Double-fault fixture mapped a kernel stack guard")
        for address in range(base, base + 16384, 4096):
            if table[(address >> 12) & 1023] & ~0x60 & 0xFFF != 3:
                raise RuntimeError("Double-fault stack page is not supervisor/writable")
    report = {**expected, "saved_eip": f"{saved_eip:#010x}",
              "hardware_cr3": f"{controls['CR3']:#010x}"}
    (artifacts / f"{mode}-double-fault.json").write_text(json.dumps(report, indent=2) + "\n")


def boot_test(qemu, project, mode, artifacts, fault=None, irq_test=False, paging=None, ram=64, interactive=True, iso=False, storage=False, cpu=None, tasks=False, user_abi=None, task_fault=False, double_fault=False, process_fault=None, syscalls=False, elf_loader=False, filesystem=False):
    if task_fault:
        fault = "ud"
    serial_artifact = artifacts / f"{mode}-serial.log"
    vga_dump = artifacts / f"{mode}-vga.bin"
    screenshot = artifacts / f"{mode}.ppm"
    image = project / ("build/tests/elf-loader.elf" if elf_loader else "build/tests/syscall.elf" if syscalls else f"build/tests/process-fault-{process_fault}.elf" if process_fault else "build/tests/task-double-fault.elf" if double_fault else "build/tests/task-fault.elf" if task_fault else f"build/tests/abi-{user_abi}.elf" if user_abi else "build/tests/task.elf" if tasks else f"build/tests/cpu-{cpu}.elf" if cpu else "build/tests/storage.elf" if storage else f"build/tests/paging-{paging}.elf" if paging else "build/tests/irq.elf" if irq_test else
                       f"build/tests/fault-{fault}.elf" if fault else "build/rum.elf")
    if filesystem:
        image = project / "build/tests/fs.elf"
    symbols = elf_symbols(image)
    boot_layout_test(symbols)
    marker = ("rum_elf_loader_test_ok" if elf_loader else "rum_syscall_test_ready" if syscalls else "rum_process_irq_ready" if process_fault == "irq" else "rum_process_fault_test_ok" if process_fault else "rum_panic_halted" if double_fault else "rum_abi_test_ok" if user_abi else "rum_task_test_ok" if tasks else "rum_cpu_test_ok" if cpu else "rum_storage_test_ok" if storage else "rum_paging_test_ok" if paging == "ok" else "rum_panic_halted" if paging else
              "rum_irq_test_ok" if irq_test else "rum_panic_halted" if fault else "rum_boot_ok")
    normal = not elf_loader and not syscalls and not process_fault and not fault and not irq_test and not paging and not storage and not cpu and not tasks and not user_abi and not double_fault
    if filesystem:
        marker, normal = "rum_fs_test_ok", False
    with tempfile.TemporaryDirectory(prefix="rum-qmp-") as temporary:
        # Keep the live writer/readers on one filesystem. DrvFs can return
        # ENODATA when a WSL guest creates/truncates a log on the Windows drive.
        serial = Path(temporary) / "serial.log"
        serial.write_text("")
        monitor = str(Path(temporary) / "qmp.sock")
        # Windows QEMU uses a loopback TCP monitor; Linux can use a Unix socket.
        port = None
        if os.name == "nt":
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reservation:
                reservation.bind(("127.0.0.1", 0))
                port = reservation.getsockname()[1]
            monitor_spec = f"tcp:127.0.0.1:{port},server=on,wait=off"
        else:
            monitor_spec = f"unix:{monitor},server=on,wait=off"
        image_args = (["-boot", "d", "-cdrom", str(project / "build/tests/recovery.iso")]
                      if mode == "iso" or iso else ["-kernel", str(image)])
        if normal and not (mode == "iso" or iso):
            image_args += ["-append", "rum.recovery"]
        args = [qemu, "-machine", "pc", "-accel", "tcg", "-m", f"{ram}M", "-display", "none",
                "-serial", f"file:{serial}", "-qmp", monitor_spec,
                "-no-reboot", "-no-shutdown", *image_args]
        process = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            deadline = time.monotonic() + 20
            while marker not in serial.read_text(errors="replace"):
                if any(marker in serial.read_text(errors="replace") for marker in ("rum_fs_test_failed", "rum_elf_loader_test_failed", "rum_syscall_test_failed", "rum_process_fault_test_failed", "rum_paging_test_failed", "rum_storage_test_failed", "rum_cpu_test_failed", "rum_task_test_failed", "rum_abi_test_failed")):
                    raise RuntimeError(serial.read_text(errors="replace"))
                if process.poll() is not None:
                    raise RuntimeError(f"QEMU exited: {process.stderr.read().decode(errors='replace')}")
                if time.monotonic() >= deadline:
                    raise RuntimeError(f"Boot timed out ({mode}). Serial output:\n{serial.read_text(errors='replace')}")
                time.sleep(0.1)
            family = socket.AF_INET if os.name == "nt" else socket.AF_UNIX
            with socket.socket(family, socket.SOCK_STREAM) as connection:
                # Dumps and screenshots write to the host filesystem; DrvFs
                # can take longer than an ordinary monitor/register request.
                connection.settimeout(20)
                connection.connect(("127.0.0.1", port) if os.name == "nt" else monitor)
                with connection.makefile("rwb") as stream:
                    greeting = json.loads(stream.readline())
                    if "QMP" not in greeting:
                        raise RuntimeError("Invalid QMP greeting")
                    qmp_command(stream, "qmp_capabilities")
                    status = qmp_command(stream, "query-status")
                    if not status["running"]:
                        raise RuntimeError(f"Guest unexpectedly stopped: {status}")
                    if syscalls or process_fault == "irq":
                        send, _, _ = guest_keyboard(stream, serial)
                        if syscalls:
                            time.sleep(0.1)
                        send("x")
                        deadline = time.monotonic() + 5
                        final_marker = "rum_syscall_test_ok" if syscalls else "rum_process_fault_test_ok"
                        failure_marker = "rum_syscall_test_failed" if syscalls else "rum_process_fault_test_failed"
                        while final_marker not in serial.read_text(errors="replace"):
                            if failure_marker in serial.read_text(errors="replace"):
                                raise RuntimeError(serial.read_text(errors="replace"))
                            if time.monotonic() >= deadline:
                                raise RuntimeError(f"User IRQ return timed out ({mode}). Serial output:\n{serial.read_text(errors='replace')}")
                            time.sleep(0.02)
                    if normal:
                        stop_at_idle(stream)
                    else:
                        qmp_command(stream, "stop")
                    registers = cpu_tables_test(stream, symbols, artifacts, mode, live=normal,
                                                user_abi=bool(user_abi), double_fault=double_fault)
                    if user_abi:
                        user_abi_memory_test(stream, symbols, artifacts, mode, registers, project, user_abi)
                    if normal:
                        physical_memory_test(stream, symbols, artifacts, mode, registers, serial.read_text(), project)
                        timer_test(stream, symbols, artifacts, mode)
                    memory = dump_ram(stream, 0xB8000, 4000, vga_dump)
                    qmp_command(stream, "screendump", {"filename": str(screenshot)})
                    rows = [memory[y * 160:(y + 1) * 160:2].decode("ascii", errors="replace").rstrip()
                            for y in range(25)]
                    screen = "\n".join(rows)
                    (artifacts / f"{mode}-screen.txt").write_text(screen + "\n")
                    expected_text = (("rum filesystem and working directory tests passed.",) if filesystem else
                                     ("rum ELF loader tests passed.",) if elf_loader else ("rum production syscall tests",) if syscalls else
                                     ("rum user fault recovery tests passed.",) if process_fault else
                                     ("rum kernel panic", "Double fault", "CPU halted.") if double_fault else
                                     ("rum user ABI and startup tests passed.",) if user_abi else
                                     ("rum kernel contexts and waiting tests passed.",) if tasks else
                                     ("rum user CPU entry and policy tests passed.",) if cpu else
                                     ("rum heap tests passed.",) if storage else
                                     ("rum physical allocator and paging tests passed.",) if paging == "ok" else
                                     ("rum kernel panic", "Page fault", "CPU halted.") if paging else
                                     ("rum IRQ return and spurious interrupt tests passed.",) if irq_test else
                                     ("rum kernel panic", FAULT_CASES[fault][2], "CPU halted.") if fault
                                     else ((project / "assets/disk/readme.txt").read_text().splitlines()[0], "[ok] Bootloader",
                                           "[ok] CPU protection", "[ok] Exception handling",
                                           "[ok] System timer", "[ok] PS/2 keyboard (US layout)",
                                           "[ok] Memory map", "[ok] Physical memory",
                                           "[ok] Virtual memory",
                                           "[ok] Kernel memory",
                                           "uptime:"))
                    for expected in expected_text:
                        if expected not in screen:
                            raise RuntimeError(f"Missing VGA text {expected!r} ({mode})")
                    if syscalls and ("W" * 128 + "errZrum_syscall_test_ok") not in serial.read_text():
                        raise RuntimeError("Production stdout/stderr bytes or final marker are incomplete")
                    if elf_loader and "Hello from rum userspace!\n" not in serial.read_text():
                        raise RuntimeError("Loaded hello program did not write through the production syscall")
                    if double_fault:
                        double_fault_test(stream, symbols, artifacts, mode, serial.read_text(), registers)
                    elif paging and paging != "ok":
                        paging_fault_test(symbols, paging, serial.read_text(), registers)
                        panic_diagnostics_test(stream, symbols, artifacts, mode, serial.read_text(), registers)
                    elif paging == "ok":
                        if "rum_paging_spaces_ok" not in serial.read_text():
                            raise RuntimeError("Missing production paging-context checks")
                        user_address_space_test(stream, symbols, artifacts, mode, serial.read_text())
                    elif fault:
                        fault_report_test(stream, symbols, artifacts, mode, fault,
                                          serial.read_text(), screen, registers)
                        panic_diagnostics_test(stream, symbols, artifacts, mode, serial.read_text(), registers, owned=task_fault)
                    elif normal and interactive:
                        keyboard_test(stream, symbols, artifacts, mode, serial)
                        recovery_console_test(stream, serial)
                    qmp_command(stream, "quit")
            print(f"PASS: {mode}, GDT/IDT/segments, " +
                  ("filesystem paths, mounted backends, retained identities, inherited cwd, OOM/exit/fault/cancel cleanup" if filesystem else
                   "validated ELF mapping, initial stack, allocation rollback, execution and cleanup" if elf_loader else
                   "production int 0x80, validated partial I/O, blocking input, register and task preservation" if syscalls else
                   "production ring-3 process entry, isolated fault recovery, parent/CR3/TSS restore, cleanup" if process_fault else
                   "hardware task gate, independent guarded stack, saved failed TSS, controlled panic" if double_fault else
                   "separate user ELF, real ring-3 startup/int 0x80, arguments/BSS/return, segment permissions" if user_abi else
                   "guarded stacks, atomic process records, exit status, context/CR3 switches, waiting/IRQ cleanup" if tasks else
                   "real ring-3 PIT/IRET, TSS stack, user registers/segments/DF, alignment, integer/I/O policy" if cpu else
                   "production heap alignment, reuse, realloc, limits and physical OOM rollback" if storage else
                   "owned user pages, checked copies, isolation, rollback, page-table/PMM ledger" if paging == "ok"
                   else "production page tables, real #PF, error/EIP/CR2, PG/WP, panic/halt" if paging
                   else "real exception, saved registers, error code, EIP, stack, VGA/serial panic, halt" if fault
                   else "IRQ return, saved registers/flags, spurious IRQ7/IRQ15" if irq_test
                   else f"{ram} MiB RAM, Multiboot/physical/paging/heap/disk recovery, PIT/PS2/PIC/shell/Snake"),
                  flush=True)
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            serial_artifact.write_bytes(serial.read_bytes())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", default="qemu-system-i386")
    focus = parser.add_mutually_exclusive_group()
    focus.add_argument("--filesystem-only", action="store_true", help="Run the focused filesystem kernel fixtures")
    focus.add_argument("--paging-only", action="store_true", help="Run the paging ownership and allocation fixture")
    args = parser.parse_args()
    project = Path(__file__).resolve().parent.parent
    artifacts = project / "build/test-artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)
    if args.paging_only:
        boot_test(args.qemu, project, "paging-ok-16", artifacts, paging="ok", ram=16)
        return
    if args.filesystem_only:
        for ram in TEST_RAM_SIZES:
            boot_test(args.qemu, project, f"filesystem-{ram}", artifacts, filesystem=True, ram=ram)
        return
    for ram in TEST_RAM_SIZES:
        for loader, iso in (("iso", True), ("elf", False)):
            boot_test(args.qemu, project, f"{loader}-processes-{ram}", artifacts,
                      ram=ram, iso=iso)
        for fault in FAULT_CASES:
            boot_test(args.qemu, project, f"fault-{fault}-{ram}", artifacts,
                      fault=fault, ram=ram)
        boot_test(args.qemu, project, f"irq-{ram}", artifacts, irq_test=True, ram=ram)
        for case in ("irq", "x87", "mmx", "sse", "io"):
            boot_test(args.qemu, project, f"cpu-{case}-{ram}", artifacts,
                      cpu=case, ram=ram)
        for case in ("null", "kernel", "readonly", "ud2", "privileged", "io", "irq"):
            boot_test(args.qemu, project, f"process-fault-{case}-{ram}", artifacts,
                      process_fault=case, ram=ram)
        boot_test(args.qemu, project, f"syscalls-{ram}", artifacts, syscalls=True, ram=ram)
        boot_test(args.qemu, project, f"elf-loader-{ram}", artifacts,
                  elf_loader=True, ram=ram)
        boot_test(args.qemu, project, f"tasks-{ram}", artifacts, tasks=True, ram=ram)
        boot_test(args.qemu, project, f"task-fault-{ram}", artifacts, task_fault=True, ram=ram)
        boot_test(args.qemu, project, f"double-fault-{ram}", artifacts, double_fault=True, ram=ram)
        for case in ("args", "limits", "hello"):
            boot_test(args.qemu, project, f"abi-{case}-{ram}", artifacts,
                      user_abi=case, ram=ram)
        boot_test(args.qemu, project, f"paging-ok-{ram}", artifacts,
                  paging="ok", ram=ram)
        for case in PAGING_FAULTS:
            boot_test(args.qemu, project, f"paging-{case}-{ram}", artifacts,
                      paging=case, ram=ram)
        boot_test(args.qemu, project, f"storage-{ram}", artifacts, storage=True, ram=ram)
        boot_test(args.qemu, project, f"filesystem-{ram}", artifacts, filesystem=True, ram=ram)
    for ram in BOOT_RAM_SIZES:
        for loader, iso in (("iso", True), ("elf", False)):
            boot_test(args.qemu, project, f"{loader}-boot-{ram}", artifacts,
                      ram=ram, interactive=False, iso=iso)


if __name__ == "__main__":
    main()
