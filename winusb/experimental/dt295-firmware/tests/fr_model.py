# SPDX-License-Identifier: GPL-2.0-only
"""Limited FR basic-instruction model. No device, interrupt or cache emulation."""


class Machine:
    def __init__(self, code, memory, stops=()):
        self.code = code
        self.memory = memory
        self.stops = set(stops)
        self.regs = [0x12340000+i for i in range(16)]
        self.rp = 0xfffffffe
        self.equal = False
        self.less = False
        self.ccr = 0xff
        self.writes = []

    def load(self, address, size):
        if size == 4 and address & 3 or size == 2 and address & 1:
            raise AssertionError('unaligned access')
        for base, data in self.memory.items():
            if base <= address and address+size <= base+len(data):
                return int.from_bytes(data[address-base:address-base+size], 'big')
        raise AssertionError(f'unmapped read {address:#x}')

    def store(self, address, value, size=4):
        if size == 4 and address & 3:
            raise AssertionError('unaligned store')
        for base, data in self.memory.items():
            if base <= address and address+size <= base+len(data):
                data[address-base:address-base+size] = (value & ((1 << (size*8))-1)).to_bytes(size, 'big')
                self.writes.append(address)
                return
        raise AssertionError(f'unmapped write {address:#x}')

    def instruction(self, pc, size):
        if pc & 1:
            raise AssertionError('unaligned instruction')
        for base, data in self.code.items():
            if base <= pc and pc+size <= base+len(data):
                return int.from_bytes(data[pc-base:pc-base+size], 'big')
        raise AssertionError(f'unmapped instruction {pc:#x}')

    def run(self, entry, limit=512):
        pc = entry
        delayed = None
        r = self.regs
        for steps in range(limit):
            if pc in self.stops or pc == 0xfffffffe:
                return pc, steps
            inst = self.instruction(pc, 2)
            after_slot, delayed = delayed, None
            at = pc
            top = inst >> 8
            i, j = (inst >> 4) & 15, inst & 15
            pc += 2
            if inst == 0x9720:
                pc = self.rp
            elif inst == 0x9f20:
                delayed = self.rp
            elif inst & 0xfff0 == 0x9f10:
                self.rp, delayed = pc + 2, r[j]
            elif inst == 0x9fa0:
                pass
            elif inst & 0xfff0 == 0x9710:
                self.rp, pc = pc, r[j]
            elif inst & 0xfff0 == 0x9700:
                pc = r[j]
            elif inst & 0xfff0 == 0x9f80:
                r[j] = self.instruction(pc, 4)
                pc += 4
            elif top == 0x9b:
                r[j] = (i << 16) | self.instruction(pc, 2)
                pc += 2
            elif inst & 0xf000 == 0xc000:
                r[j] = (inst >> 4) & 255
            elif top == 0x8b:
                r[j] = r[i]
            elif top == 0x8f and not inst & 1:
                # stm1 stores high registers in descending order.
                for reg in range(14, 7, -1):
                    if inst & (1 << (15 - reg)):
                        r[15] -= 4
                        self.store(r[15], r[reg])
            elif top == 0x8d and not inst & 0x80:
                for reg in range(8, 15):
                    if inst & (1 << (reg - 8)):
                        r[reg] = self.load(r[15], 4)
                        r[15] += 4
            elif inst == 0x1781:
                r[15] -= 4
                self.store(r[15], self.rp)
            elif inst == 0x0781:
                self.rp = self.load(r[15], 4)
                r[15] += 4
            elif inst & 0xfff0 == 0x0700 and j != 15:
                r[j] = self.load(r[15], 4)
                r[15] += 4
            elif top == 0xa0:
                r[j] = (r[j]+i) & 0xffffffff
            elif top == 0xa1:
                r[j] = (r[j]+i-16) & 0xffffffff
            elif top == 0xa2:
                r[j] = (r[j]+r[i]) & 0xffffffff
            elif top == 0xa3:
                r[15] += 4 * (j + 16 * i - (256 if i & 8 else 0))
            elif inst & 0xfff0 == 0x9780:
                byte = r[j] & 255
                r[j] = byte if byte < 128 else 0xffffff00 | byte
            elif top == 0xa8:
                self.equal = r[j] == i
                self.less = r[j] < i
            elif top == 0xaa:
                self.equal = r[j] == r[i]
                self.less = r[j] < r[i]
            elif top == 0x04:
                r[j] = self.load(r[i], 4)
            elif top == 0x06:
                r[j] = self.load(r[i], 1)
            elif top in (0x01, 0x02):
                r[j] = self.load((r[13]+r[i]) & 0xffffffff, 2 if top == 0x01 else 1)
            elif top == 0x14:
                self.store(r[i], r[j])
            elif top == 0x16:
                self.store(r[i], r[j], 1)
            elif top == 0x83:
                self.ccr &= inst & 255
            elif top == 0x92:
                r[j] |= r[i]
            elif top == 0x82:
                r[j] &= r[i]
                self.equal = r[j] == 0
            elif top == 0xae:
                # SUBN Rj,Ri: Ri - Rj、フラグは変えない。
                r[j] = (r[j]-r[i]) & 0xffffffff
            elif top in (0xe0, 0xe2, 0xe3, 0xe4, 0xe5, 0xee, 0xf0, 0xf2, 0xf3, 0xfe, 0xff):
                disp = inst & 255
                if disp & 128:
                    disp -= 256
                condition = top & 15
                take = condition == 0 or (condition == 2 and self.equal) or \
                       (condition == 3 and not self.equal) or (condition == 4 and self.less) or \
                       (condition == 5 and not self.less) or (condition == 14 and (self.less or self.equal)) or \
                       (condition == 15 and not (self.less or self.equal))
                if take:
                    if top >= 0xf0:
                        delayed = pc+disp*2
                    else:
                        pc += disp*2
            else:
                raise AssertionError(f'unsupported instruction {inst:04x} at {pc-2:#x}')
            if after_slot is not None:
                if pc != at+2 or delayed is not None:
                    raise AssertionError('unsupported control/long instruction in delay slot')
                pc = after_slot
        raise AssertionError('finite instruction budget exceeded')
