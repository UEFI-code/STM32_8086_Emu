#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>

#define MEM_SIZE 4096 // 4KB virtual memory
#define IVT_SIZE 256*4

#define FLAG_CF 0x0001
#define FLAG_ZF 0x0040
#define FLAG_SF 0x0080
#define FLAG_OF 0x0800
#define FLAG_IF 0x0200

uint8_t mem[MEM_SIZE] = {0};

uint16_t ax, bx, cx, dx;
uint16_t sp, bp, si, di;
uint16_t cs, ds, ss, es;
uint16_t ip;
uint16_t flags;

uint8_t has_interrupt, int_num;

void raise_interrupt(uint8_t num)
{
    if (flags & FLAG_IF)
    {
        has_interrupt = 1;
        int_num = num;
        printf("Interrupt %d raised\n", num);
    }
}

static void *interrupt_trigger(void *arg)
{
    (void)arg;
    printf("Interrupt trigger thread started\n");
    while (1)
    {
        sleep(5);
        raise_interrupt(0x08);
    }
    return NULL;
}

static void dump_regs(void)
{
    printf("AX=%04X BX=%04X CX=%04X DX=%04X SP=%04X IP=%04X CF=%d ZF=%d SF=%d OF=%d IF=%d\n",
        ax,
        bx,
        cx,
        dx,
        sp,
        ip,
        (flags & FLAG_CF) ? 1 : 0,
        (flags & FLAG_ZF) ? 1 : 0,
        (flags & FLAG_SF) ? 1 : 0,
        (flags & FLAG_OF) ? 1 : 0,
        (flags & FLAG_IF) ? 1 : 0
    );
}

#define PHY_IP ((cs << 4) + ip)
#define PHY_SP ((ss << 4) + sp)

static uint16_t read_imm16(uint16_t addr)
{
    return mem[addr] | (mem[addr + 1] << 8);
}

static uint16_t get_reg16(uint8_t reg)
{
    switch (reg & 7)
    {
        case 0: return ax;
        case 1: return cx;
        case 2: return dx;
        case 3: return bx;
        case 4: return sp;
        case 5: return bp;
        case 6: return si;
        default: return di;
    }
}

static void set_reg16(uint8_t reg, uint16_t value)
{
    switch (reg & 7)
    {
        case 0: ax = value; break;
        case 1: cx = value; break;
        case 2: dx = value; break;
        case 3: bx = value; break;
        case 4: sp = value; break;
        case 5: bp = value; break;
        case 6: si = value; break;
        default: di = value; break;
    }
}

static uint8_t get_reg8(uint8_t reg)
{
    switch (reg & 7)
    {
        case 0: return ax & 0xFF;
        case 1: return cx & 0xFF;
        case 2: return dx & 0xFF;
        case 3: return bx & 0xFF;
        case 4: return ax >> 8;
        case 5: return cx >> 8;
        case 6: return dx >> 8;
        default: return bx >> 8;
    }
}

static void set_reg8(uint8_t reg, uint8_t value)
{
    switch (reg & 7)
    {
        case 0: ax = (ax & 0xFF00) | value; break;
        case 1: cx = (cx & 0xFF00) | value; break;
        case 2: dx = (dx & 0xFF00) | value; break;
        case 3: bx = (bx & 0xFF00) | value; break;
        case 4: ax = (ax & 0x00FF) | ((uint16_t)value << 8); break;
        case 5: cx = (cx & 0x00FF) | ((uint16_t)value << 8); break;
        case 6: dx = (dx & 0x00FF) | ((uint16_t)value << 8); break;
        default: bx = (bx & 0x00FF) | ((uint16_t)value << 8); break;
    }
}

static uint16_t modrm_address(uint8_t modrm, uint16_t *instruction_ip)
{
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t rm = modrm & 7;
    uint16_t offset = 0;
    uint16_t segment = ds;

    if (mod == 0 && rm == 6)
    {
        offset = read_imm16(PHY_IP + *instruction_ip);
        *instruction_ip += 2;
    }
    else
    {
        switch (rm)
        {
            case 0: offset = bx + si; break;
            case 1: offset = bx + di; break;
            case 2: offset = bp + si; segment = ss; break;
            case 3: offset = bp + di; segment = ss; break;
            case 4: offset = si; break;
            case 5: offset = di; break;
            case 6: offset = bp; segment = ss; break;
            default: offset = bx; break;
        }

        if (mod == 1)
            offset += (int8_t)mem[PHY_IP + *instruction_ip++];
        else if (mod == 2)
        {
            offset += (int16_t)read_imm16(PHY_IP + *instruction_ip);
            *instruction_ip += 2;
        }
    }
    return (segment << 4) + offset;
}

static uint8_t jcc_taken(uint8_t opcode)
{
    switch (opcode)
    {
        case 0x70: return flags & FLAG_OF;
        case 0x71: return !(flags & FLAG_OF);
        case 0x72: return flags & FLAG_CF;
        case 0x73: return !(flags & FLAG_CF);
        case 0x74: return flags & FLAG_ZF;
        case 0x75: return !(flags & FLAG_ZF);
        case 0x76: return (flags & FLAG_ZF) || (flags & FLAG_CF);
        case 0x77: return !(flags & FLAG_CF) && !(flags & FLAG_ZF);
        case 0x78: return flags & FLAG_SF;
        case 0x79: return !(flags & FLAG_SF);
        case 0x7A: return flags & 0x0004;
        case 0x7B: return !(flags & 0x0004);
        case 0x7C: return !!((flags & FLAG_SF) ^ !!(flags & FLAG_OF));
        case 0x7D: return !((flags & FLAG_SF) ^ !!(flags & FLAG_OF));
        case 0x7E: return (flags & FLAG_ZF) || !!((flags & FLAG_SF) ^ !!(flags & FLAG_OF));
        default: return !(flags & FLAG_ZF) && !((flags & FLAG_SF) ^ !!(flags & FLAG_OF));
    }
}

static void push16(uint16_t value)
{
    sp -= 2;
    mem[PHY_SP] = value & 0xFF;
    mem[PHY_SP + 1] = value >> 8;
}

static uint16_t pop16(void)
{
    uint16_t value = mem[PHY_SP] | (mem[PHY_SP + 1] << 8);
    sp += 2;
    return value;
}

static uint16_t do_sub(uint16_t a, uint16_t b)
{
    flags &= ~(FLAG_CF | FLAG_ZF | FLAG_SF);
    if (a == b)
        flags |= FLAG_ZF;
    if (a < b)
    {
        flags |= FLAG_CF; // set carry flag if AX < value
        flags |= FLAG_SF; // set sign flag if AX < value
    }
    if (((a ^ b) & (a ^ (a - b))) & 0x8000) // overflow check
        flags |= FLAG_OF;
    return a - b;
}

int main() {
    printf("Entered 8086 emulator\n");
    // create a thread to trigger interrupts
    pthread_t interrupt_thread;
    pthread_create(&interrupt_thread, NULL, interrupt_trigger, NULL);

    mem[IVT_SIZE] = 0x90; // NOP

    mem[IVT_SIZE+1] = 0xB8; // MOV AX, 0x1234
    mem[IVT_SIZE+2] = 0x34;
    mem[IVT_SIZE+3] = 0x12;

    mem[IVT_SIZE+4] = 0xBB; // MOV BX, 0x5678
    mem[IVT_SIZE+5] = 0x78;
    mem[IVT_SIZE+6] = 0x56;

    mem[IVT_SIZE+7] = 0x40; // INC AX
    mem[IVT_SIZE+8] = 0x4B; // DEC BX

    mem[IVT_SIZE+9] = 0x05; // ADD AX, 0x0002
    mem[IVT_SIZE+10] = 0x02;
    mem[IVT_SIZE+11] = 0x00;

    mem[IVT_SIZE+12] = 0x2D; // SUB AX, 0x0001
    mem[IVT_SIZE+13] = 0x01;
    mem[IVT_SIZE+14] = 0x00;

    mem[IVT_SIZE+15] = 0xBC; // MOV SP, 0x1000
    mem[IVT_SIZE+16] = 0x00;
    mem[IVT_SIZE+17] = 0x10;

    mem[IVT_SIZE+18] = 0x50; // PUSH AX
    mem[IVT_SIZE+19] = 0x58; // POP AX

    mem[IVT_SIZE+20] = 0xEB; // JMP short +2
    mem[IVT_SIZE+21] = 0x02;

    mem[IVT_SIZE+22] = 0x90; // skipped NOP
    mem[IVT_SIZE+23] = 0x90; // skipped NOP

    mem[IVT_SIZE+24] = 0x31; // XOR AX, AX

    mem[IVT_SIZE+25] = 0xB9; // MOV CX, 0x0003
    mem[IVT_SIZE+26] = 0x03;
    mem[IVT_SIZE+27] = 0x00;

    mem[IVT_SIZE+28] = 0x41; // INC CX
    mem[IVT_SIZE+29] = 0x49; // DEC CX

    mem[IVT_SIZE+30] = 0x92; // XCHG AX, DX

    mem[IVT_SIZE+31] = 0x04; // ADD AL, 0x10
    mem[IVT_SIZE+32] = 0x10;

    mem[IVT_SIZE+33] = 0x3D; // CMP AX, 0x0010
    mem[IVT_SIZE+34] = 0x10;
    mem[IVT_SIZE+35] = 0x00;

    mem[IVT_SIZE+36] = 0x74; // JZ +3
    mem[IVT_SIZE+37] = 0x03;

    mem[IVT_SIZE+38] = 0x90; // skipped NOP
    mem[IVT_SIZE+39] = 0x90; // skipped NOP
    mem[IVT_SIZE+40] = 0x90; // skipped NOP

    mem[IVT_SIZE+41] = 0xE8; // CALL +2
    mem[IVT_SIZE+42] = 0x02;
    mem[IVT_SIZE+43] = 0x00;

    mem[IVT_SIZE+44] = 0x90; // NOP
    mem[IVT_SIZE+45] = 0x90; // NOP
    mem[IVT_SIZE+46] = 0xFA; // CLI
    mem[IVT_SIZE+47] = 0xFB; // STI

    mem[IVT_SIZE+48] = 0xF4; // HLT
    mem[IVT_SIZE+49] = 0x40; // INC AX
    mem[IVT_SIZE+50] = 0xEB; // JMP -4
    mem[IVT_SIZE+51] = -4;

    // interrupt vector 0x08 -> 0000:0200
    mem[0x08 * 4] = 0x00;
    mem[0x08 * 4 + 1] = 0x02;
    mem[0x08 * 4 + 2] = 0x00;
    mem[0x08 * 4 + 3] = 0x00;

    // handler set ax to 0x2333
    mem[0x0200] = 0xB8; // MOV AX, 0x2333
    mem[0x0201] = 0x33;
    mem[0x0202] = 0x23;
    mem[0x0203] = 0xCF; // IRET

    ip = IVT_SIZE;
    printf("Starting execution at IP: 0x%04X\n", ip);
    while (ip + 6 < MEM_SIZE) 
    {
        // check for interrupts first
        if (has_interrupt)
        {
            has_interrupt = 0;
            push16(flags);
            flags &= ~(FLAG_IF);
            push16(cs);
            push16(ip);
            // set CS:IP to interrupt vector
            ip = read_imm16(int_num * 4);
            cs = read_imm16(int_num * 4 + 2);
            printf("Jumping to interrupt handler at CS:IP 0x%04X:0x%04X\n", cs, ip);
            continue;
        }
        switch (mem[PHY_IP])
        {
            case 0x90: // NOP
                printf("NOP at CS:IP 0x%04X:0x%04X\n", cs, ip);
                ip++;
                break;
            case 0x91:
            case 0x92:
            case 0x93:
            case 0x94:
            case 0x95:
            case 0x96:
            case 0x97: // XCHG AX, reg16
            {
                uint8_t reg = mem[PHY_IP] - 0x90;
                static const char *const names[] = {"AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI"};
                uint16_t tmp = ax;
                ax = get_reg16(reg);
                set_reg16(reg, tmp);
                printf("XCHG AX, %s\n", names[reg]);
                ip++;
                break;
            }
            case 0x98: // CBW
                ax = (ax & 0x0080) ? (ax | 0xFF00) : (ax & 0x00FF);
                printf("CBW -> 0x%04X\n", ax);
                ip++;
                break;
            case 0x99: // CWD
                dx = (ax & 0x8000) ? 0xFFFF : 0x0000;
                printf("CWD -> DX:AX 0x%04X:0x%04X\n", dx, ax);
                ip++;
                break;
            case 0x9C: // PUSHF
                push16(flags);
                printf("PUSHF\n");
                ip++;
                break;
            case 0x9D: // POPF
                flags = pop16();
                printf("POPF -> 0x%04X\n", flags);
                ip++;
                break;
            case 0xF8: // CLC
                flags &= ~FLAG_CF;
                printf("CLC\n");
                ip++;
                break;
            case 0xF9: // STC
                flags |= FLAG_CF;
                printf("STC\n");
                ip++;
                break;
            case 0xFC: // CLD
                flags &= ~0x0400;
                printf("CLD\n");
                ip++;
                break;
            case 0xFD: // STD
                flags |= 0x0400;
                printf("STD\n");
                ip++;
                break;
            case 0xF4: // HLT
                sleep(1);
                printf("HLT at CS:IP 0x%04X:0x%04X\n", cs, ip);
                ip++;
                break;
            case 0x40: // INC AX
                ax++;
                printf("INC AX -> 0x%04X\n", ax);
                ip++;
                break;
            case 0x42:
            case 0x43:
            case 0x44:
            case 0x45:
            case 0x46:
            case 0x47: // INC r16
            {
                uint8_t reg = mem[PHY_IP] - 0x40;
                set_reg16(reg, get_reg16(reg) + 1);
                ip++;
                break;
            }
            case 0x41: // INC CX
                cx++;
                printf("INC CX -> 0x%04X\n", cx);
                ip++;
                break;
            case 0x49: // DEC CX
                cx--;
                printf("DEC CX -> 0x%04X\n", cx);
                ip++;
                break;
            case 0x48:
            case 0x4A:
            case 0x4C:
            case 0x4D:
            case 0x4E:
            case 0x4F: // DEC r16
            {
                uint8_t reg = mem[PHY_IP] - 0x48;
                set_reg16(reg, get_reg16(reg) - 1);
                ip++;
                break;
            }
            case 0x4B: // DEC BX
                bx--;
                printf("DEC BX -> 0x%04X\n", bx);
                ip++;
                break;
            case 0x05: // ADD AX, imm16
                ax += read_imm16(PHY_IP + 1);
                flags = (ax == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                printf("ADD AX -> 0x%04X\n", ax);
                ip += 3;
                break;
            case 0x0D: // OR AX, imm16
            {
                ax |= read_imm16(PHY_IP + 1);
                flags = (ax == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                ip += 3;
                break;
            }
            case 0x88: // MOV r/m8, r8
            case 0x89: // MOV r/m16, r16
            case 0x8A: // MOV r8, r/m8
            case 0x8B: // MOV r16, r/m16
            {
                uint8_t opcode = mem[PHY_IP];
                uint8_t modrm = mem[PHY_IP + 1];
                uint8_t mod = (modrm >> 6) & 3;
                uint8_t reg = (modrm >> 3) & 7;
                uint8_t rm = modrm & 7;
                uint16_t instruction_ip = 2;
                uint16_t address = modrm_address(modrm, &instruction_ip);
                if (opcode == 0x88)
                {
                    if (mod == 3) set_reg8(rm, get_reg8(reg));
                    else mem[address] = get_reg8(reg);
                    ip += instruction_ip;
                }
                else if (opcode == 0x89)
                {
                    if (mod == 3) set_reg16(rm, get_reg16(reg));
                    else
                    {
                        uint16_t value = get_reg16(reg);
                        mem[address] = value & 0xFF;
                        mem[address + 1] = value >> 8;
                    }
                    ip += instruction_ip;
                }
                else if (opcode == 0x8A)
                {
                    if (mod == 3) set_reg8(reg, get_reg8(rm));
                    else set_reg8(reg, mem[address]);
                    ip += instruction_ip;
                }
                else
                {
                    if (mod == 3) set_reg16(reg, get_reg16(rm));
                    else set_reg16(reg, mem[address] | (mem[address + 1] << 8));
                    ip += instruction_ip;
                }
                break;
            }
            case 0x04: // ADD AL, imm8
                ax = (ax & 0xFF00) | ((ax + mem[PHY_IP + 1]) & 0x00FF);
                printf("ADD AL -> 0x%02X\n", ax & 0xFF);
                ip += 2;
                break;
            case 0x80:
            case 0x81:
            case 0x83: // Group 1: r/m, imm
            {
                uint8_t opcode = mem[PHY_IP];
                uint8_t modrm = mem[PHY_IP + 1];
                uint8_t mod = (modrm >> 6) & 3;
                uint8_t group = (modrm >> 3) & 7;
                uint8_t rm = modrm & 7;
                uint16_t instruction_ip = 2;
                uint16_t address = modrm_address(modrm, &instruction_ip);
                uint16_t imm;

                if (opcode == 0x80)
                    imm = mem[PHY_IP + instruction_ip++];
                else if (opcode == 0x81)
                {
                    imm = read_imm16(PHY_IP + instruction_ip);
                    instruction_ip += 2;
                }
                else
                {
                    uint8_t imm8 = mem[PHY_IP + instruction_ip++];
                    imm = (imm8 & 0x80) ? (0xFF00 | imm8) : imm8;
                }

                uint16_t old = (opcode == 0x80) ? get_reg8(rm) : get_reg16(rm);
                uint16_t result = old;
                if (mod == 3)
                {
                    switch (group)
                    {
                        case 0: result = old + imm; break;
                        case 1: result = old | imm; break;
                        case 2: result = old + imm + !!(flags & FLAG_CF); break;
                        case 3: result = old - imm - !!(flags & FLAG_CF); break;
                        case 4: result = old & imm; break;
                        case 5: result = old - imm; break;
                        case 6: result = old ^ imm; break;
                        case 7: do_sub(old, imm); break;
                    }
                    if (group != 7)
                    {
                        flags = (result == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                        if (opcode == 0x80) set_reg8(rm, (uint8_t)result);
                        else set_reg16(rm, result);
                    }
                }
                else
                {
                    if (opcode == 0x80)
                    {
                        old = mem[address];
                        switch (group)
                        {
                            case 0: result = old + imm; break;
                            case 1: result = old | imm; break;
                            case 4: result = old & imm; break;
                            case 5: result = old - imm; break;
                            case 6: result = old ^ imm; break;
                            case 7: do_sub(old, imm); break;
                            default: result = old; break;
                        }
                        if (group != 7) mem[address] = (uint8_t)result;
                    }
                    else
                    {
                        old = mem[address] | (mem[address + 1] << 8);
                        switch (group)
                        {
                            case 0: result = old + imm; break;
                            case 1: result = old | imm; break;
                            case 4: result = old & imm; break;
                            case 5: result = old - imm; break;
                            case 6: result = old ^ imm; break;
                            case 7: do_sub(old, imm); break;
                            default: result = old; break;
                        }
                        if (group != 7)
                        {
                            mem[address] = result & 0xFF;
                            mem[address + 1] = result >> 8;
                        }
                    }
                }
                ip += instruction_ip;
                break;
            }
            case 0x2D: // SUB AX, imm16
            {
                uint16_t value = read_imm16(PHY_IP + 1);
                ax = do_sub(ax, value);
                printf("SUB AX, 0x%04X -> 0x%04X\n", value, ax);
                ip += 3;
                break;
            }
            case 0x25: // AND AX, imm16
                ax &= read_imm16(PHY_IP + 1);
                flags = (ax == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                ip += 3;
                break;
            case 0x35: // XOR AX, imm16
                ax ^= read_imm16(PHY_IP + 1);
                flags = (ax == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                ip += 3;
                break;
            case 0xA9: // TEST AX, imm16
            {
                uint16_t result = ax & read_imm16(PHY_IP + 1);
                flags = (result == 0) ? (flags | FLAG_ZF) : (flags & ~FLAG_ZF);
                ip += 3;
                break;
            }
            case 0x3D: // CMP AX, imm16
            {
                uint16_t value = read_imm16(PHY_IP + 1);
                do_sub(ax, value);
                printf("CMP AX, 0x%04X\n", value);
                ip += 3;
                break;
            }
            case 0x31: // XOR AX, AX
                ax = 0;
                printf("XOR AX, AX\n");
                ip++;
                break;
            case 0xB0:
            case 0xB1:
            case 0xB2:
            case 0xB3:
            case 0xB4:
            case 0xB5:
            case 0xB6:
            case 0xB7: // MOV r8, imm8
            {
                uint8_t reg = mem[PHY_IP] - 0xB0;
                set_reg8(reg, mem[PHY_IP + 1]);
                ip += 2;
                break;
            }
            case 0xB8: // MOV AX, imm16
                ax = read_imm16(PHY_IP + 1);
                printf("MOV AX, 0x%04X\n", ax);
                ip += 3;
                break;
            case 0xB9: // MOV CX, imm16
                cx = read_imm16(PHY_IP + 1);
                printf("MOV CX, 0x%04X\n", cx);
                ip += 3;
                break;
            case 0xBB: // MOV BX, imm16
                bx = read_imm16(PHY_IP + 1);
                printf("MOV BX, 0x%04X\n", bx);
                ip += 3;
                break;
            case 0xBC: // MOV SP, imm16
                sp = read_imm16(PHY_IP + 1);
                printf("MOV SP, 0x%04X\n", sp);
                ip += 3;
                break;
            case 0xBA:
            case 0xBD:
            case 0xBE:
            case 0xBF: // MOV r16, imm16
            {
                uint8_t reg = mem[PHY_IP] - 0xB8;
                set_reg16(reg, read_imm16(PHY_IP + 1));
                ip += 3;
                break;
            }
            case 0x50: // PUSH AX
                push16(ax);
                printf("PUSH AX\n");
                ip++;
                break;
            case 0x51:
            case 0x52:
            case 0x53:
            case 0x54:
            case 0x55:
            case 0x56:
            case 0x57: // PUSH r16
            {
                uint8_t reg = mem[PHY_IP] - 0x50;
                push16(get_reg16(reg));
                ip++;
                break;
            }
            case 0x58: // POP AX
                ax = pop16();
                printf("POP AX -> 0x%04X\n", ax);
                ip++;
                break;
            case 0x59:
            case 0x5A:
            case 0x5B:
            case 0x5C:
            case 0x5D:
            case 0x5E:
            case 0x5F: // POP r16
            {
                uint8_t reg = mem[PHY_IP] - 0x58;
                set_reg16(reg, pop16());
                ip++;
                break;
            }
            case 0x74: // JZ short
                if (flags & FLAG_ZF)
                {
                    printf("JZ taken\n");
                    ip += 2 + (int8_t)mem[PHY_IP + 1];
                }
                else
                {
                    printf("JZ not taken\n");
                    ip += 2;
                }
                break;
            case 0x70:
            case 0x71:
            case 0x72:
            case 0x73:
            case 0x75:
            case 0x76:
            case 0x77:
            case 0x78:
            case 0x79:
            case 0x7A:
            case 0x7B:
            case 0x7C:
            case 0x7D:
            case 0x7E:
            case 0x7F: // Jcc short
            {
                uint8_t opcode = mem[PHY_IP];
                if (jcc_taken(opcode))
                    ip += 2 + (int8_t)mem[PHY_IP + 1];
                else
                    ip += 2;
                break;
            }
            case 0xC3: // RET
                ip = pop16();
                printf("RET\n");
                break;
            case 0xC2: // RET imm16
            {
                uint16_t imm = read_imm16(PHY_IP + 1);
                ip = pop16();
                sp += imm;
                printf("RET 0x%04X\n", imm);
                break;
            }
            case 0xCB: // RETF
                ip = pop16();
                cs = pop16();
                printf("RETF\n");
                break;
            case 0xCA: // RETF imm16
            {
                uint16_t imm = read_imm16(PHY_IP + 1);
                ip = pop16();
                cs = pop16();
                sp += imm;
                printf("RETF 0x%04X\n", imm);
                break;
            }
            case 0xCC: // INT 3
                int_num = 3;
                has_interrupt = 1;
                printf("INT 3\n");
                ip++;
                break;
            case 0xCD: // INT imm8
            {
                int_num = mem[PHY_IP + 1];
                has_interrupt = 1;
                printf("INT 0x%02X\n", int_num);
                ip += 2;
                break;
            }
            case 0xCF: // IRET
                ip = pop16();
                cs = pop16();
                flags = pop16();
                printf("IRET -> CS:IP 0x%04X:0x%04X\n", cs, ip);
                break;
            case 0xE8: // CALL near
            {
                uint16_t return_ip = ip + 3;

                push16(return_ip);

                ip += 3 + (int16_t)read_imm16(PHY_IP + 1);
                printf("CALL near\n");
                break;
            }
            case 0x9A: // CALL far ptr16:ptr16
            {
                uint16_t new_ip = read_imm16(PHY_IP + 1);
                uint16_t new_cs = read_imm16(PHY_IP + 3);
                push16(cs);
                push16(ip + 5);
                cs = new_cs;
                ip = new_ip;
                printf("CALL far 0x%04X:0x%04X\n", cs, ip);
                break;
            }
            case 0xE0:
            case 0xE1:
            case 0xE2: // LOOPNZ / LOOPZ / LOOP
            {
                uint8_t opcode = mem[PHY_IP];
                cx--;
                if (cx != 0 &&
                    ((opcode == 0xE2) ||
                     (opcode == 0xE1 && (flags & FLAG_ZF)) ||
                     (opcode == 0xE0 && !(flags & FLAG_ZF))))
                    ip += 2 + (int8_t)mem[PHY_IP + 1];
                else
                    ip += 2;
                break;
            }
            case 0xE3: // JCXZ short
                if (cx == 0)
                    ip += 2 + (int8_t)mem[PHY_IP + 1];
                else
                    ip += 2;
                break;
            case 0xFA: // CLI
                flags &= ~FLAG_IF;
                printf("CLI -> IF=0\n");
                ip++;
                break;
            case 0xFB: // STI
                flags |= FLAG_IF;
                printf("STI -> IF=1\n");
                ip++;
                break;
            case 0xEB: // JMP short
                printf("JMP short %d\n", (int8_t)mem[PHY_IP + 1]);
                ip += 2 + (int8_t)mem[PHY_IP + 1];
                break;
            case 0xE9: // JMP near
                ip += 3 + (int16_t)read_imm16(PHY_IP + 1);
                printf("JMP near\n");
                break;
            case 0xEA: // JMP far ptr16:ptr16
            {
                uint16_t new_ip = read_imm16(PHY_IP + 1);
                uint16_t new_cs = read_imm16(PHY_IP + 3);
                ip = new_ip;
                cs = new_cs;
                printf("JMP far 0x%04X:0x%04X\n", cs, ip);
                break;
            }
            default:
                printf("Unknown opcode: 0x%02X at CS:IP 0x%04X:0x%04X\n", mem[PHY_IP], cs, ip);
                // should we goto exception handler?
                goto fin;
        }
        dump_regs();
    }
fin:
    printf("Quitting emulator\n");
    return 0;
}