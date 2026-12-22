# Card-only resident for the development IOP. All branches and references to
# private data are PC-relative. Only the fourteen export words need rebasing.
    .set noreorder
    .set noat
    .set nomacro
    .text
    .globl _start
exports:
    .word 0x41c00000, 0, 0x0103
    .asciz "secrman"
    .word fault0, fault1, fault2, fault3, command, device, authenticate
    .word fault7, fault8, fault9, fault10, fault11, fault12, fault13, 0

    .ascii "ARC1"                 # private lifetime notification layout v1
handlers:
    .word 0, 0                    # command, device ID
    .word 0, 0                    # active physical port, invalidated

_start:
    addiu $sp,$sp,-24
    sw    $ra,20($sp)
    sw    $s0,16($sp)
    bal   1f
    nop
1:  addiu $s0,$ra,exports-1b
    bal   publish
    move  $a0,$s0
    bnez  $v0,done
    addiu $a0,$s0,fault14-exports
    addiu $a1,$s0,fault15-exports
    bal   set_boot
    addiu $a2,$s0,fault16-exports
    beqz  $v0,done
    nop
    bal   unpublish
    move  $a0,$s0
    li    $v0,-1
done:
    lw    $s0,16($sp)
    lw    $ra,20($sp)
    addiu $sp,$sp,24
    jr    $ra
    nop

    .macro unsupported n
fault\n:
    break \n
    .endm
    .irp n,0,1,2,3,7,8,9,10,11,12,13,14,15,16
    unsupported \n
    .endr

command:
    move  $t0,$ra
    bal   1f
    nop
1:  addiu $t1,$ra,handlers-1b
    move  $ra,$t0
    lw    $t2,0($t1)
    lw    $t3,8($t1)
    beq   $t2,$a0,1f
    nop
    sw    $t3,12($t1)             # invalidate an active caller even on ABA
1:
    jr    $ra
    sw    $a0,0($t1)

device:
    move  $t0,$ra
    bal   1f
    nop
1:  addiu $t1,$ra,handlers-1b
    move  $ra,$t0
    jr    $ra
    sw    $a0,4($t1)

# Command, phase, frame kind (or drive input count), scratch offset.
# Only the card sees reversed words. The two drive replies are contiguous.
    .equ CONTROL,0
    .equ READ,1
    .equ WRITE,2
    .equ ID,24
steps:
    .byte 0xf3,0,CONTROL,0
reset_drive:
    .byte 0x80,0,1,ID
    .byte 0xf7,1,CONTROL,0
    .byte 0xf0,0,CONTROL,0
    .byte 0x81,0,1,ID
    .byte 0xf0,1,READ,0
    .byte 0xf0,2,READ,8
    .byte 0x82,0,16,0
    .byte 0xf0,3,CONTROL,0
    .byte 0xf0,4,READ,0
    .byte 0x83,0,8,0
    .byte 0xf0,5,CONTROL,0
    .byte 0x8f,0,0,0
    .byte 0x84,0,0,0
    .byte 0x85,0,0,12
    .byte 0xf0,6,WRITE,16
    .byte 0xf0,7,WRITE,8
    .byte 0xf0,8,CONTROL,0
    .byte 0xf0,9,CONTROL,0
    .byte 0xf0,10,CONTROL,0
    .byte 0xf0,11,WRITE,0
    .byte 0xf0,12,CONTROL,0
    .byte 0xf0,13,CONTROL,0
    .byte 0xf0,14,CONTROL,0
    .byte 0xf0,15,READ,0
    .byte 0xf0,16,CONTROL,0
    .byte 0xf0,17,READ,8
    .byte 0x86,0,16,0
    .byte 0xf0,18,CONTROL,0
    .byte 0xf0,19,READ,0
    .byte 0x87,0,8,0
    .byte 0x8f,0,0,0
    .byte 0xf0,20,CONTROL,0
    .byte 0x88,0,0,0
end_steps:

# 16 bytes of outgoing arguments, 32 bytes scratch, drive reply, descriptor,
# separate TX/RX and callee saves. No session data lives in the module.
    .equ DATA,16
    .equ REPLY,48
    .equ DESC,64
    .equ TX,320
    .equ RX,336
    .equ SAVES,352
    .equ FRAME,392
authenticate:
    move  $v0,$zero
    bnez  $a1,reject
    addiu $t0,$a0,-2
    sltiu $t1,$t0,2
    beqz  $t1,reject
    sll   $t0,$t0,3
    bne   $t0,$a2,reject
    move  $t1,$ra
    bal   1f
    nop
1:  addiu $t0,$ra,handlers-1b
    move  $ra,$t1
    lw    $t9,0($t0)
    lw    $t2,8($t0)
    beqz  $t9,reject
    andi  $t3,$t9,3
    or    $t2,$t2,$t3
    bnez  $t2,reject
    sll   $t2,$t9,3
    srl   $t2,$t2,24             # physical address below 2 MiB
    bnez  $t2,reject
    nop
    sw    $a0,8($t0)
    addiu $sp,$sp,-FRAME
    sw    $ra,SAVES+36($sp)
    sw    $gp,SAVES+32($sp)
    sw    $s7,SAVES+28($sp)
    sw    $s6,SAVES+24($sp)
    sw    $s5,SAVES+20($sp)
    sw    $s4,SAVES+16($sp)
    sw    $s3,SAVES+12($sp)
    sw    $s2,SAVES+8($sp)
    sw    $s1,SAVES+4($sp)
    sw    $s0,SAVES($sp)
    move  $s0,$t0
    move  $s1,$a0
    move  $s4,$t9
    sb    $a2,DATA+ID($sp)
    addiu $s2,$s0,steps-handlers
next_step:
    lw    $t1,12($s0)
    lbu   $t0,0($s2)
    bnez  $t1,cancel
    nop
    sltiu $t0,$t0,0xf0
    bnez  $t0,drive
    nop
    bal   card
    nop
    beqz  $v0,failed
    nop
advance:
    lw    $t1,12($s0)
    addiu $s2,$s2,4
    bnez  $t1,cancel
    addiu $t0,$s0,end_steps-handlers
    bne   $s2,$t0,next_step
    nop
    b     finish
    li    $v0,1

drive:
    lbu   $s6,0($s2)
    li    $s3,32
send:
    lbu   $a1,3($s2)
    addiu $a3,$sp,REPLY
    addu  $a1,$a1,$sp
    lbu   $a2,2($s2)
    addiu $a1,$a1,DATA
    li    $t0,-1
    sb    $t0,REPLY($sp)
    bal   scmd
    move  $a0,$s6
    li    $t0,1
    bne   $v0,$t0,failed
    nop
    lbu   $t1,REPLY($sp)
    li    $t2,0x8f
    beqz  $t1,drive_ok
    nop
    bne   $t1,$t0,failed
    nop
    bne   $s6,$t2,failed
    addiu $s3,$s3,-1
    bnez  $s3,send
    nop
    b     failed
    nop
drive_ok:
    addiu $t0,$s6,-0x84
    sltiu $t0,$t0,2
    beqz  $t0,advance
    nop
    lbu   $t0,3($s2)
    addiu $t1,$sp,REPLY+1
    addu  $t0,$t0,$sp
    addiu $t2,$t1,12
1:  lbu   $t3,0($t1)
    addiu $t1,$t1,1
    sb    $t3,DATA($t0)
    bne   $t1,$t2,1b
    addiu $t0,$t0,1
    b     advance
    nop

failed:
    lw    $t1,12($s0)
    nop
    bnez  $t1,cancel
    nop
    # No cleanup for the first two steps. Until selection succeeds only
    # the card needs resetting. After that attempt both resets once.
    addiu $t0,$s0,steps-handlers
    subu  $s3,$s2,$t0
    sltiu $t1,$s3,8
    bnez  $t1,failure_result
    move  $s2,$t0
    bal   card
    nop
    lw    $t1,12($s0)
    sltiu $t0,$s3,20
    bnez  $t1,cancel
    nop
    bnez  $t0,failure_result
    nop
    li    $a0,0x80
    addiu $a1,$sp,DATA+ID
    li    $a2,1
    bal   scmd
    addiu $a3,$sp,REPLY
    li    $t0,1
    bne   $v0,$t0,cancel
    nop
    lbu   $t1,REPLY($sp)
    nop
    beqz  $t1,failure_result
    nop
cancel:
    li    $a0,0x8c
    move  $a1,$zero
    move  $a2,$zero
    bal   scmd
    addiu $a3,$sp,REPLY
failure_result:
    move  $v0,$zero
finish:
    # Wipe the transfer area, including the opaque scratch words.
    addiu $t0,$sp,SAVES
1:  addiu $t0,$t0,-4
    bne   $t0,$sp,1b
    sw    $zero,0($t0)
    sw    $zero,12($s0)
    sw    $zero,8($s0)
    lw    $s0,SAVES($sp)
    lw    $s1,SAVES+4($sp)
    lw    $s2,SAVES+8($sp)
    lw    $s3,SAVES+12($sp)
    lw    $s4,SAVES+16($sp)
    lw    $s5,SAVES+20($sp)
    lw    $s6,SAVES+24($sp)
    lw    $s7,SAVES+28($sp)
    lw    $gp,SAVES+32($sp)
    lw    $ra,SAVES+36($sp)
    addiu $sp,$sp,FRAME
reject:
    jr    $ra
    nop

# One synchronous PIO frame. Never trust status left by an earlier call.
card:
    move  $s7,$ra
    addiu $t0,$sp,DESC
    addiu $t1,$sp,SAVES
1:  sw    $zero,0($t0)
    addiu $t0,$t0,4
    bne   $t0,$t1,1b
    nop
    addiu $a2,$sp,DESC
    sll   $t0,$s1,2
    addu  $t0,$t0,$a2
    lui   $t1,0xff06
    ori   $t1,$t1,0x0505
    sw    $t1,4($t0)
    lui   $t1,3
    ori   $t1,$t1,0xffff
    sw    $t1,20($t0)
    lbu   $s6,2($s2)
    li    $t0,5
    beqz  $s6,1f
    nop
    li    $t0,14
1:  sw    $t0,108($a2)
    sw    $t0,112($a2)
    sll   $t1,$t0,8
    sll   $t0,$t0,18
    or    $t0,$t0,$t1
    ori   $t0,$t0,0x40
    or    $t0,$t0,$s1
    sw    $t0,40($a2)
    addiu $t0,$sp,TX
    addiu $t1,$sp,RX
    sw    $t0,116($a2)
    sw    $t1,120($a2)
    li    $t0,0x81
    sb    $t0,TX($sp)
    lbu   $t0,0($s2)
    lbu   $t1,1($s2)
    sb    $t0,TX+1($sp)
    sb    $t1,TX+2($sp)
    li    $t0,WRITE
    bne   $s6,$t0,callback
    nop
    lbu   $t0,3($s2)
    addiu $t1,$sp,TX+3
    addu  $t0,$t0,$sp
    addiu $t0,$t0,DATA+7
    bal   reverse_word
    nop
    sb    $t3,TX+11($sp)
callback:
    lw    $t1,12($s0)
    move  $a0,$s1
    bnez  $t1,cancel
    move  $a1,$zero
    move  $a3,$zero
    move  $t9,$s4
    jalr  $t9
    nop
    lw    $gp,SAVES+32($sp)
    li    $t0,1
    bne   $v0,$t0,bad_frame
    nop
    lw    $t1,DESC($sp)
    li    $t0,0x1100
    bne   $t1,$t0,bad_frame
    nop
    li    $t1,WRITE
    li    $t0,3
    bne   $s6,$t1,1f
    nop
    li    $t0,12
1:  addu  $t1,$sp,$t0
    move  $t2,$sp
2:  lbu   $t3,RX($t2)
    addiu $t2,$t2,1
    bnez  $t3,bad_frame
    nop
    bne   $t2,$t1,2b
    nop
    lbu   $t0,RX($t1)
    li    $t2,0x2b
    bne   $t0,$t2,bad_frame
    nop
    beqz  $s6,1f
    li    $t0,4
    li    $t0,13
1:  addu  $t0,$t0,$sp
    lbu   $t1,RX($t0)
    li    $t2,0x55
    bne   $t1,$t2,bad_frame
    nop
    li    $t0,READ
    bne   $s6,$t0,good_frame
    nop
    lbu   $t1,3($s2)
    addiu $t0,$sp,RX+11
    addu  $t1,$sp,$t1
    bal   reverse_word
    addiu $t1,$t1,DATA
    lbu   $t0,RX+12($sp)
    nop
    bne   $t3,$t0,bad_frame
    nop
good_frame:
    jr    $s7
    li    $v0,1
bad_frame:
    jr    $s7
    move  $v0,$zero

# t0 points to the last source byte, t1 to the first destination byte.
reverse_word:
    addiu $t2,$t0,-8
    move  $t3,$zero
1:  lbu   $t4,0($t0)
    addiu $t0,$t0,-1
    xor   $t3,$t3,$t4
    sb    $t4,0($t1)
    bne   $t0,$t2,1b
    addiu $t1,$t1,1
    jr    $ra
    nop

    .macro stub name, ordinal
\name:
    jr    $ra
    addiu $zero,$zero,\ordinal
    .endm
    .word 0x41e00000, 0, 0x0101
    .ascii "loadcore"
    stub publish,6
    stub unpublish,7
    .word 0, 0
    .word 0x41e00000, 0, 0x0101
    .asciz "modload"
    stub set_boot,12
    .word 0, 0
    .word 0x41e00000, 0, 0x0101
    .asciz "cdvdman"
    stub scmd,29
    .word 0, 0
    .balign 16,0                  # same section extent across GNU targets
