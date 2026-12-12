.section .text, "ax"
.code32
.global rum_worker_entry
.type rum_worker_entry, @function
rum_worker_entry:
    cld
    xor %ebp, %ebp
    sub $12, %esp
    push %eax
    call rum_worker_main
    ud2
.size rum_worker_entry, . - rum_worker_entry
.section .note.GNU-stack, "", @progbits
