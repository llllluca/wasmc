;; wasmc: not from the upstream suite. Redundant bounds checks (emit.c,
;; checked_covers()).
;;
;; Within a block, an access through the same address value as an earlier
;; checked one, with its last byte at the same offset or below, needs no
;; check: the earlier check proved it in bounds and the memory never
;; shrinks. Everything else must keep its check: a larger offset, another
;; block (the table is cleared at each block start), another address value,
;; and the checks forgotten when the table of 16 addresses is full. These
;; tests trap exactly where each kept check must trap, and check that the
;; stores before a trap happened (no check moved earlier). wabt's
;; spectest-interp gave the expected values.

(module
  (memory 1)

  ;; same block, same address: offset 0 then 8, or 8 then 0
  (func (export "up") (param $p i32) (result i32)
    (i32.add (i32.load (local.get $p)) (i32.load offset=8 (local.get $p))))
  (func (export "down") (param $p i32) (result i32)
    (i32.add (i32.load offset=8 (local.get $p)) (i32.load (local.get $p))))
  ;; a byte, then a word at the same offset: a larger last byte
  (func (export "widen") (param $p i32) (result i32)
    (i32.add (i32.load8_u (local.get $p)) (i32.load (local.get $p))))

  ;; read-modify-write: the store reuses the load's check
  (func (export "inc") (param $p i32)
    (i32.store (local.get $p) (i32.add (i32.load (local.get $p)) (i32.const 1))))
  (func (export "get") (param $p i32) (result i32)
    (i32.load (local.get $p)))
  (func (export "set") (param $p i32) (param $v i32)
    (i32.store (local.get $p) (local.get $v)))

  ;; the larger access in another block: its check stays
  (func (export "other_block") (param $p i32) (param $c i32) (result i32)
    (local $r i32)
    (local.set $r (i32.load offset=8 (local.get $p)))
    (if (local.get $c)
      (then (local.set $r (i32.add (local.get $r)
                                   (i32.load offset=12 (local.get $p))))))
    (local.get $r))

  ;; a loop: each iteration checks again; the stores before the trap happen
  (func (export "fill") (param $p i32) (param $n i32)
    (local $i i32)
    (block $done
      (loop $next
        (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
        (i32.store (i32.add (local.get $p) (i32.shl (local.get $i) (i32.const 2)))
                   (i32.add (local.get $i) (i32.const 100)))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next))))

  ;; 18 address values in one block: the table forgets the first ones, whose
  ;; later accesses are checked again
  (func (export "many") (param $p i32) (param $q i32) (result i32)
    (local $s i32)
    (local.set $s (i32.load (local.get $q)))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 4)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 8)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 12)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 16)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 20)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 24)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 28)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 32)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 36)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 40)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 44)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 48)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 52)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 56)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 60)))))
    (local.set $s (i32.add (local.get $s) (i32.load (i32.add (local.get $p) (i32.const 64)))))
    ;; q again, 4 bytes further: checked again, may trap
    (i32.add (local.get $s) (i32.load offset=4 (local.get $q))))

  (func (export "grow") (result i32) (memory.grow (i32.const 1)))
)

;; same block, same address
(invoke "set" (i32.const 65520) (i32.const 5))
(invoke "set" (i32.const 65528) (i32.const 7))
(assert_return (invoke "up" (i32.const 65520)) (i32.const 12))
(assert_return (invoke "down" (i32.const 65520)) (i32.const 12))
(assert_trap (invoke "up" (i32.const 65528)) "out of bounds memory access")
(assert_trap (invoke "down" (i32.const 65528)) "out of bounds memory access")
(assert_return (invoke "up" (i32.const 65524)) (i32.const 0))
(assert_return (invoke "widen" (i32.const 65532)) (i32.const 0))
(assert_trap (invoke "widen" (i32.const 65533)) "out of bounds memory access")

;; read-modify-write at the end of the memory
(invoke "inc" (i32.const 65532))
(invoke "inc" (i32.const 65532))
(assert_return (invoke "get" (i32.const 65532)) (i32.const 2))
(assert_trap (invoke "inc" (i32.const 65533)) "out of bounds memory access")
(assert_return (invoke "get" (i32.const 65532)) (i32.const 2))

;; another block
(assert_return (invoke "other_block" (i32.const 65520) (i32.const 0)) (i32.const 7))
(assert_return (invoke "other_block" (i32.const 65520) (i32.const 1)) (i32.const 9))
(assert_return (invoke "other_block" (i32.const 65524) (i32.const 0)) (i32.const 2))
(assert_trap (invoke "other_block" (i32.const 65524) (i32.const 1)) "out of bounds memory access")

;; a loop: 4 words fit from 65520, the 5th traps after 4 stores
(assert_trap (invoke "fill" (i32.const 65520) (i32.const 10)) "out of bounds memory access")
(assert_return (invoke "get" (i32.const 65520)) (i32.const 100))
(assert_return (invoke "get" (i32.const 65532)) (i32.const 103))

;; the table full: q's second access is checked again
(assert_return (invoke "many" (i32.const 0) (i32.const 65528)) (i32.const 205))
(assert_trap (invoke "many" (i32.const 0) (i32.const 65532)) "out of bounds memory access")

;; after memory.grow the checks still hold, the bound only grows
(assert_return (invoke "grow") (i32.const 1))
(assert_return (invoke "up" (i32.const 65528)) (i32.const 102))
(assert_return (invoke "down" (i32.const 131056)) (i32.const 0))
(assert_trap (invoke "down" (i32.const 131064)) "out of bounds memory access")

;; Hoisting (hoisted_last()): a check takes the largest last byte of the
;; later accesses through the same address, but never past a store, a call,
;; global.set or another trap: what they do must happen before the trap.
(module
  (memory 1)
  (global $g (mut i32) (i32.const 0))
  (func $poke (param i32) (i32.store (i32.const 16) (local.get 0)))
  (func (export "get") (param i32) (result i32) (i32.load (local.get 0)))
  (func (export "gget") (result i32) (global.get $g))

  ;; past loads only: the trap comes earlier, the same trap
  (func (export "loads") (param $p i32) (param $q i32) (result i32)
    (i32.add (i32.add (i32.load (local.get $p)) (i32.load (local.get $q)))
             (i32.load offset=8 (local.get $p))))
  ;; a store to another address in between: it happens before the trap
  (func (export "store") (param $p i32) (param $q i32) (result i32)
    (local $x i32)
    (local.set $x (i32.load (local.get $p)))
    (i32.store (local.get $q) (i32.const 77))
    (i32.add (local.get $x) (i32.load offset=8 (local.get $p))))
  ;; a call in between: it happens before the trap
  (func (export "call") (param $p i32) (result i32)
    (local $x i32)
    (local.set $x (i32.load (local.get $p)))
    (call $poke (i32.const 88))
    (i32.add (local.get $x) (i32.load offset=8 (local.get $p))))
  ;; global.set in between: it happens before the trap
  (func (export "gset") (param $p i32) (result i32)
    (local $x i32)
    (local.set $x (i32.load (local.get $p)))
    (global.set $g (i32.const 99))
    (i32.add (local.get $x) (i32.load offset=8 (local.get $p))))
  ;; a division by zero in between: its trap comes first
  (func (export "div") (param $p i32) (param $d i32) (result i32)
    (local $x i32)
    (local.set $x (i32.load (local.get $p)))
    (local.set $x (i32.div_u (local.get $x) (local.get $d)))
    (i32.add (local.get $x) (i32.load offset=8 (local.get $p))))
)

(assert_return (invoke "loads" (i32.const 65524) (i32.const 0)) (i32.const 0))
(assert_trap (invoke "loads" (i32.const 65528) (i32.const 0))
             "out of bounds memory access")

(assert_trap (invoke "store" (i32.const 65528) (i32.const 32))
             "out of bounds memory access")
(assert_return (invoke "get" (i32.const 32)) (i32.const 77))

(assert_trap (invoke "call" (i32.const 65528)) "out of bounds memory access")
(assert_return (invoke "get" (i32.const 16)) (i32.const 88))

(assert_trap (invoke "gset" (i32.const 65528)) "out of bounds memory access")
(assert_return (invoke "gget") (i32.const 99))

(assert_trap (invoke "div" (i32.const 65528) (i32.const 0))
             "integer divide by zero")
(assert_trap (invoke "div" (i32.const 65528) (i32.const 1))
             "out of bounds memory access")
