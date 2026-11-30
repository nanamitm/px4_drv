# SPDX-License-Identifier: GPL-2.0-only
"""Assemble the instruction subset that unit_feeder.s uses, for the FR model tests.

GNU BinutilsのFR30向けasがない環境でも、フィーダーのソースそのものを命令モデルで実行する
ための限定的なアセンブラー。符号化はGNU Binutilsの cpu/fr30.cpu による。製品のビルドには
使わず、GNU asで作ったイメージがある場合はtest_unit_feeder.pyがバイト列の一致を確認する。
"""
import re

REGISTER = re.compile(r'r(1[0-5]|[0-9])$')
# 2バイトの命令: (上位バイト, オペランドの形)
TWO = {'ld': (0x04, 'ind_src'), 'st': (0x14, 'ind_dst'), 'mov': (0x8b, 'rr'), 'and': (0x82, 'rr'),
       'addn': (0xa2, 'rr'), 'subn': (0xae, 'rr'), 'cmp': (0xaa, 'rr')}
IMMEDIATE4 = {'addn': 0xa0, 'addn2': 0xa1, 'cmp': 0xa8}
BRANCH = {'bra': 0xe0, 'beq': 0xe2, 'bne': 0xe3, 'bc': 0xe4, 'bnc': 0xe5}


def register(text):
    match = REGISTER.match(text.strip())
    if not match:
        raise ValueError(f'not a general register: {text}')
    return int(match.group(1))


def lines(source, defines):
    """Strip comments and resolve .ifdef/.ifndef/.endif; yield the remaining statements."""
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    skipping = []
    for raw in source.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith('.ifndef'):
            skipping.append(line.split()[1] in defines)
            continue
        if line.startswith('.ifdef'):
            skipping.append(line.split()[1] not in defines)
            continue
        if line == '.endif':
            skipping.pop()
            continue
        if any(skipping):
            continue
        yield line


def assemble(source, base, defines=None):
    """Return (code, labels) for the statements of `source` placed at `base`."""
    symbols = dict(defines or {})
    statements = []
    for line in lines(source, symbols):
        if line.startswith(('.section', '.global')):
            continue
        if line.startswith('.equ'):
            name, expression = (part.strip() for part in line[4:].split(',', 1))
            symbols[name] = evaluate(expression, symbols)
            continue
        if line.endswith(':'):
            statements.append(('label', line[:-1]))
            continue
        mnemonic, _, operands = line.partition(' ')
        statements.append((mnemonic, [part.strip() for part in operands.split(',')] if operands else []))
    labels = {}
    address = base
    for mnemonic, operands in statements:
        if mnemonic == 'label':
            labels[operands] = address
        else:
            address += {'ldi:32': 6, 'ldi:20': 4}.get(mnemonic, 2)
    code = bytearray()
    for mnemonic, operands in statements:
        if mnemonic == 'label':
            continue
        code += encode(mnemonic, operands, symbols, labels, base + len(code))
    return bytes(code), labels


def evaluate(expression, symbols):
    expression = expression.strip().lstrip('#')
    names = {name: value for name, value in symbols.items() if isinstance(value, int)}
    if not re.fullmatch(r'[\w\s()+\-*]+', expression):
        raise ValueError(f'unsupported expression: {expression}')
    return eval(expression, {'__builtins__': {}}, names)  # noqa: S307 (試験専用、記号と算術のみ)


def encode(mnemonic, operands, symbols, labels, address):
    if mnemonic in ('ldi:32', 'ldi:20', 'ldi:8'):
        value, target = evaluate(operands[0], symbols), register(operands[1])
        if mnemonic == 'ldi:32':
            return bytes((0x9f, 0x80 | target)) + (value & 0xffffffff).to_bytes(4, 'big')
        if mnemonic == 'ldi:20':
            if not 0 <= value < 1 << 20:
                raise ValueError('ldi:20 immediate out of range')
            return bytes((0x9b, (value >> 16) << 4 | target)) + (value & 0xffff).to_bytes(2, 'big')
        if not 0 <= value < 256:
            raise ValueError('ldi:8 immediate out of range')
        return (0xc000 | value << 4 | target).to_bytes(2, 'big')
    if mnemonic in BRANCH:
        displacement = labels[operands[0]] - (address + 2)
        if displacement & 1 or not -256 <= displacement < 256:
            raise ValueError(f'branch to {operands[0]} out of range')
        return bytes((BRANCH[mnemonic], (displacement // 2) & 0xff))
    if mnemonic in IMMEDIATE4 and operands[0].startswith('#'):
        value = evaluate(operands[0], symbols)
        if mnemonic == 'addn2':
            value += 16
        if not 0 <= value < 16:
            raise ValueError(f'{mnemonic} immediate out of range')
        return bytes((IMMEDIATE4[mnemonic], value << 4 | register(operands[1])))
    if mnemonic in TWO:
        top, form = TWO[mnemonic]
        if form == 'ind_src':  # ld @Rj,Ri
            source, target = register(operands[0].lstrip('@')), register(operands[1])
        elif form == 'ind_dst':  # st Ri,@Rj
            target, source = register(operands[0]), register(operands[1].lstrip('@'))
        else:  # op Rj,Ri
            source, target = register(operands[0]), register(operands[1])
        return bytes((top, source << 4 | target))
    raise ValueError(f'unsupported instruction: {mnemonic} {operands}')
