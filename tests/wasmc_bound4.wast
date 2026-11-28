;; wasmc: not from the upstream suite. The bounds checks of a function that
;; keeps WAMR's bound for 4-byte accesses (size - 4) in s4 (emit.c,
;; bounds_check(), em_t.bound_adj).
;;
;; wasmc picks that bound when a function has more 4-byte accesses at
;; offset 0 (last byte at 3, then checked without an addi) than accesses
;; whose last byte is at 0. Its other checks are adjusted by 3: a last byte
;; at 0, 1 or 2 adds to s4, one beyond 3 subtracts, and a large offset is
;; added to the address minus 3. Each function below has two 4-byte loads at
;; offset 0 to get that bound, and each access has its own address
;; parameter, so that no check covers another (checked_covers()). The tests
;; sit on both sides of every boundary. The upstream functions, with one
;; access each, do not get this bound with the other accesses. wabt's
;; spectest-interp gave the expected values.

(module
  (memory 1)
  (func (export "set8") (param i32 i32)
    (i32.store8 (local.get 0) (local.get 1)))

  ;; last byte at 3 (twice, to get the bound), then at 0, 1 and 2
  (func (export "mix") (param $a i32) (param $b i32) (param $c i32)
                       (param $d i32) (param $e i32) (result i32)
    (i32.add
      (i32.add (i32.load (local.get $a)) (i32.load (local.get $b)))
      (i32.add
        (i32.add (i32.load8_u (local.get $c)) (i32.load16_u (local.get $d)))
        (i32.load8_u offset=2 (local.get $e)))))

  ;; last byte at 7 and a large offset (beyond 2048 + 3)
  (func (export "far") (param $a i32) (param $b i32) (param $f i32)
                       (param $g i32) (result i64)
    (i64.add
      (i64.extend_i32_u
        (i32.add (i32.load (local.get $a)) (i32.load (local.get $b))))
      (i64.add (i64.load (local.get $f))
               (i64.extend_i32_u (i32.load offset=60000 (local.get $g))))))
)

(invoke "set8" (i32.const 65535) (i32.const 7))
(invoke "set8" (i32.const 65534) (i32.const 1))
(invoke "set8" (i32.const 0) (i32.const 2))

;; in bounds: every access at its last valid address
(assert_return (invoke "mix" (i32.const 65532) (i32.const 0) (i32.const 65535)
                             (i32.const 65534) (i32.const 65533))
               (i32.const 0x07010711))
;; one byte past the end, access by access
(assert_trap (invoke "mix" (i32.const 65533) (i32.const 0) (i32.const 0)
                           (i32.const 0) (i32.const 0))
             "out of bounds memory access")
(assert_trap (invoke "mix" (i32.const 0) (i32.const 65533) (i32.const 0)
                           (i32.const 0) (i32.const 0))
             "out of bounds memory access")
(assert_trap (invoke "mix" (i32.const 0) (i32.const 0) (i32.const 65536)
                           (i32.const 0) (i32.const 0))
             "out of bounds memory access")
(assert_trap (invoke "mix" (i32.const 0) (i32.const 0) (i32.const 0)
                           (i32.const 65535) (i32.const 0))
             "out of bounds memory access")
(assert_trap (invoke "mix" (i32.const 0) (i32.const 0) (i32.const 0)
                           (i32.const 0) (i32.const 65534))
             "out of bounds memory access")

(assert_return (invoke "far" (i32.const 0) (i32.const 0) (i32.const 65528)
                             (i32.const 5532))
               (i64.const 0x0701000007010004))
(assert_trap (invoke "far" (i32.const 0) (i32.const 0) (i32.const 65529)
                           (i32.const 0))
             "out of bounds memory access")
(assert_trap (invoke "far" (i32.const 0) (i32.const 0) (i32.const 0)
                           (i32.const 5533))
             "out of bounds memory access")
(assert_trap (invoke "far" (i32.const 0) (i32.const 0) (i32.const 0)
                           (i32.const -1))
             "out of bounds memory access")
