"""纯标准库实现的 ELF GNU Build ID 读取。

服务侧用它在试跑前核对插件库的 Build ID，与 worker 通过 dladdr
从实际函数地址反查得到的 Build ID 互相印证（不依赖 binutils）。
"""
from __future__ import annotations

import struct
from pathlib import Path

PT_NOTE = 4
NT_GNU_BUILD_ID = 3
ELFMAG = b"\x7fELF"


class ElfError(RuntimeError):
    """文件不是合法 ELF 或不含 GNU Build ID。"""


def read_build_id(path: str | Path) -> str:
    """返回 ELF 文件的 GNU Build ID（小写十六进制）。"""
    data = Path(path).read_bytes()
    if len(data) < 16 or data[:4] != ELFMAG:
        raise ElfError(f"{path} 不是 ELF 文件")

    elf_class = data[4]  # 1=32 位, 2=64 位
    elf_data = data[5]   # 1=小端, 2=大端
    if elf_data == 1:
        endian = "<"
    elif elf_data == 2:
        endian = ">"
    else:
        raise ElfError(f"{path} ELF 数据编码非法")

    if elf_class == 2:
        # Elf64_Ehdr: e_phoff @0x20 (8), e_phentsize @0x36 (2), e_phnum @0x38 (2)
        e_phoff = struct.unpack_from(endian + "Q", data, 0x20)[0]
        e_phentsize = struct.unpack_from(endian + "H", data, 0x36)[0]
        e_phnum = struct.unpack_from(endian + "H", data, 0x38)[0]
        ph_fmt = endian + "IIQQQQIIQQ"  # Elf64_Phdr，共 56 字节
        note_p_type, note_p_offset, note_p_filesz = 0, 2, 5
    elif elf_class == 1:
        # Elf32_Ehdr: e_phoff @0x1C (4), e_phentsize @0x2A (2), e_phnum @0x2C (2)
        e_phoff = struct.unpack_from(endian + "I", data, 0x1C)[0]
        e_phentsize = struct.unpack_from(endian + "H", data, 0x2A)[0]
        e_phnum = struct.unpack_from(endian + "H", data, 0x2C)[0]
        ph_fmt = endian + "IIIIIIII"  # Elf32_Phdr，共 32 字节
        note_p_type, note_p_offset, note_p_filesz = 0, 1, 4
    else:
        raise ElfError(f"{path} ELF 类别非法")

    for i in range(e_phnum):
        base = e_phoff + i * e_phentsize
        ph = struct.unpack_from(ph_fmt, data, base)
        if ph[note_p_type] != PT_NOTE:
            continue
        offset = ph[note_p_offset]
        end = offset + ph[note_p_filesz]
        # 在 PT_NOTE 段内遍历 Elf{N}_Nhdr（32/64 位头部布局相同：3 个 word）
        while offset + 12 <= end:
            n_namesz, n_descsz, n_type = struct.unpack_from(endian + "III", data, offset)
            name_off = offset + 12
            desc_off = (name_off + n_namesz + 3) & ~3
            desc_end = (desc_off + n_descsz + 3) & ~3
            if desc_end > end:
                break
            name = data[name_off:name_off + n_namesz]
            if n_type == NT_GNU_BUILD_ID and name == b"GNU\x00":
                return data[desc_off:desc_off + n_descsz].hex()
            offset = desc_end

    raise ElfError(f"{path} 中未找到 GNU Build ID")
