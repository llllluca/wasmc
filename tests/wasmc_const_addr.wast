;; wasmc: not from the upstream suite. Loads and stores at constant
;; addresses (emit.c, const_address()).
;;
;; An access at a constant address whose last byte is within the initial
;; memory (mem_bound_min) is in bounds whatever the memory's size, since the
;; memory never shrinks: wasmc emits no bounds check and folds the address
;; into the load/store offset (memory base + offset, or li + add above 2043).
;; The others keep the run-time check. These tests sit on both sides of each
;; boundary: the end of the initial memory, the end of a grown memory, an
;; initially empty memory, addresses that wrap past 4 GiB, and the offsets
;; where the folding switches from base + offset to li + add.

;; one page: bound 65535
(module
  (memory 1)
  (func (export "store32") (param i32)
    (i32.store (i32.const 65532) (local.get 0)))
  (func (export "load32_last") (result i32)
    (i32.load (i32.const 65532)))
  (func (export "load32_last_off") (result i32)
    (i32.load offset=65532 (i32.const 0)))
  (func (export "load32_past") (result i32)
    (i32.load (i32.const 65533)))
  (func (export "load32_past_off") (result i32)
    (i32.load offset=65533 (i32.const 0)))
  (func (export "load8_last") (result i32)
    (i32.load8_u (i32.const 65535)))
  (func (export "load8_past") (result i32)
    (i32.load8_u (i32.const 65536)))
  (func (export "store64") (param i64)
    (i64.store (i32.const 65528) (local.get 0)))
  (func (export "load64_last") (result i64)
    (i64.load (i32.const 65528)))
  (func (export "load64_past") (result i64)
    (i64.load offset=65521 (i32.const 8)))
  (func (export "load_wrap") (result i32)
    (i32.load offset=1 (i32.const -1)))
  (func (export "load_wrap_off") (result i32)
    (i32.load offset=4294967295 (i32.const 4)))

  ;; the folding: offset 2043 still fits with the high word at +4, 2044
  ;; takes li + add
  (func (export "store64_at") (param i32 i64)
    (i64.store (local.get 0) (local.get 1)))
  (func (export "load64_2043") (result i64)
    (i64.load offset=2000 (i32.const 43)))
  (func (export "load64_2044") (result i64)
    (i64.load offset=44 (i32.const 2000)))
  (func (export "load32_hi_2044") (result i32)
    (i32.load (i32.const 2048)))
  (func (export "store16_far") (param i32)
    (i32.store16 offset=1040 (i32.const 40000) (local.get 0)))
  (func (export "load16_far") (result i32)
    (i32.load16_s (i32.const 41040)))

  ;; above the initial memory: valid only after memory.grow
  (func (export "grow") (result i32)
    (memory.grow (i32.const 1)))
  (func (export "store_page2") (param i32)
    (i32.store (i32.const 65536) (local.get 0)))
  (func (export "load_page2_last") (result i32)
    (i32.load offset=131068 (i32.const 0)))
  (func (export "load_page2_past") (result i32)
    (i32.load offset=131069 (i32.const 0)))
)

(assert_return (invoke "load32_last") (i32.const 0))
(invoke "store32" (i32.const 0x11223344))
(assert_return (invoke "load32_last") (i32.const 0x11223344))
(assert_return (invoke "load32_last_off") (i32.const 0x11223344))
(assert_return (invoke "load8_last") (i32.const 0x11))
(assert_trap (invoke "load32_past") "out of bounds memory access")
(assert_trap (invoke "load32_past_off") "out of bounds memory access")
(assert_trap (invoke "load8_past") "out of bounds memory access")

(invoke "store64" (i64.const 0x0102030405060708))
(assert_return (invoke "load64_last") (i64.const 0x0102030405060708))
(assert_trap (invoke "load64_past") "out of bounds memory access")
(assert_trap (invoke "load_wrap") "out of bounds memory access")
(assert_trap (invoke "load_wrap_off") "out of bounds memory access")

(invoke "store64_at" (i32.const 2043) (i64.const 0x1112131415161718))
(assert_return (invoke "load64_2043") (i64.const 0x1112131415161718))
(invoke "store64_at" (i32.const 2044) (i64.const 0x2122232425262728))
(assert_return (invoke "load64_2044") (i64.const 0x2122232425262728))
(assert_return (invoke "load32_hi_2044") (i32.const 0x21222324))
(invoke "store16_far" (i32.const 0xfedc))
(assert_return (invoke "load16_far") (i32.const -292))

(assert_trap (invoke "store_page2" (i32.const 7)) "out of bounds memory access")
(assert_trap (invoke "load_page2_last") "out of bounds memory access")
(assert_return (invoke "grow") (i32.const 1))
(invoke "store_page2" (i32.const 7))
(assert_return (invoke "load_page2_last") (i32.const 0))
(assert_trap (invoke "load_page2_past") "out of bounds memory access")

;; initially empty memory: every access is checked at run time
(module
  (memory 0)
  (func (export "load0") (result i32)
    (i32.load8_u (i32.const 0)))
  (func (export "store0") (param i32)
    (i32.store (i32.const 16) (local.get 0)))
  (func (export "load16") (result i32)
    (i32.load offset=12 (i32.const 4)))
  (func (export "grow") (result i32)
    (memory.grow (i32.const 1)))
)

(assert_trap (invoke "load0") "out of bounds memory access")
(assert_trap (invoke "store0" (i32.const 5)) "out of bounds memory access")
(assert_return (invoke "grow") (i32.const 0))
(assert_return (invoke "load0") (i32.const 0))
(invoke "store0" (i32.const 5))
(assert_return (invoke "load16") (i32.const 5))

;; two pages: an address in the second page needs no check
(module
  (memory 2)
  (func (export "store") (param i32)
    (i32.store offset=70000 (i32.const 0) (local.get 0)))
  (func (export "load") (result i32)
    (i32.load (i32.const 70000)))
  (func (export "load_last") (result i32)
    (i32.load (i32.const 131068)))
  (func (export "load_past") (result i32)
    (i32.load (i32.const 131069)))
)

(invoke "store" (i32.const 99))
(assert_return (invoke "load") (i32.const 99))
(assert_return (invoke "load_last") (i32.const 0))
(assert_trap (invoke "load_past") "out of bounds memory access")
