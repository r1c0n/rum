.section .text
.global thread_probe_entry
.type thread_probe_entry, @function
thread_probe_entry:
    mov %esp, %edx
    sub $8, %esp
    push %edx
    push %eax
    call thread_probe_worker
    ud2
.section .note.GNU-stack,"",@progbits
