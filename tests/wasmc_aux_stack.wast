;; wasmc: not from the upstream suite. The auxiliary stack check (emit.c,
;; emit_global(), aotfmt.tex "Auxiliary stack").
;;
;; In a module laid out by a C toolchain (exported immutable __data_end and
;; __heap_base, the stack pointer the first mutable i32 global at or below
;; the heap base), a global.set of the stack pointer traps when the new value
;; is at or below the stack's boundary ("wasm auxiliary stack overflow") or
;; above its bottom ("wasm auxiliary stack underflow"). WAMR takes the bottom
;; from the AOT file, the stack pointer's initial value 1024, and the size,
;; 1024 - __data_end = 512: the boundary is 512. The check reads both from
;; exec_env, which wasmc keeps in a frame slot (load_exec_env()): "set" is a
;; leaf, "call_set" sets after a call.
;;
;; These traps are WAMR's, not WebAssembly's: wabt's spectest-interp gave
;; the values of the assert_return commands only.

(module
  (memory 1)
  (global $sp (mut i32) (i32.const 1024))
  (global $data_end i32 (i32.const 512))
  (global $heap_base i32 (i32.const 1024))
  (export "__data_end" (global $data_end))
  (export "__heap_base" (global $heap_base))
  (func $nop)
  (func (export "set") (param i32) (global.set $sp (local.get 0)))
  (func (export "get") (result i32) (global.get $sp))
  (func (export "call_set") (param i32)
    (call $nop)
    (global.set $sp (local.get 0)))
)

;; within [boundary + 1, bottom]
(invoke "set" (i32.const 600))
(assert_return (invoke "get") (i32.const 600))
(invoke "set" (i32.const 513))
(assert_return (invoke "get") (i32.const 513))
(invoke "set" (i32.const 1024))
(assert_return (invoke "get") (i32.const 1024))

;; at or below the boundary: overflow, and the global keeps its value
(assert_trap (invoke "set" (i32.const 512)) "wasm auxiliary stack overflow")
(assert_trap (invoke "set" (i32.const 0)) "wasm auxiliary stack overflow")
(assert_return (invoke "get") (i32.const 1024))

;; above the bottom: underflow
(assert_trap (invoke "set" (i32.const 1025)) "wasm auxiliary stack underflow")
(assert_trap (invoke "set" (i32.const -1)) "wasm auxiliary stack underflow")
(assert_return (invoke "get") (i32.const 1024))

;; the same after a call
(invoke "call_set" (i32.const 700))
(assert_return (invoke "get") (i32.const 700))
(assert_trap (invoke "call_set" (i32.const 100)) "wasm auxiliary stack overflow")
(assert_trap (invoke "call_set" (i32.const 2000)) "wasm auxiliary stack underflow")
(assert_return (invoke "get") (i32.const 700))
