/* Freestanding x86-64 workload shared by the Pin and DynamoRIO checks.
 * No loader or C library instructions precede the measured code. */
.global _start
.text
_start:
  lea arena(%rip), %rsi
  movq $13, 4092(%rsi)
  movq 4092(%rsi), %rax
  xor %ecx, %ecx
  mov $4096, %edx
again:
  mov %ecx, %edi
  shl $12, %edi
  mov (%rsi,%rdi), %rax
  add $1, %rax
  mov %rax, (%rsi,%rdi)
  call second_page
  add $17, %ecx
  and $127, %ecx
  sub $1, %edx
  jne again
  mov $60, %eax
  xor %edi, %edi
  syscall
.balign 4096
second_page:
  ret
.bss
.balign 4096
arena:
  .skip 128 * 4096
.section .note.GNU-stack,"",@progbits
