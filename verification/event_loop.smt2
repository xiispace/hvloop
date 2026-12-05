; Run with z3 verification/event_loop.smt2. Both counterexample queries
; should be unsatisfiable. Integers represent native clock ticks and bytes.
(set-logic QF_LIA)

; A live one-shot expires, is cancelled, or is closed. The native scheduler
; may wake at ANY time (including early after rounding or interval clamping).
; The dispatch guard rearms on an early wake. A due wake consumes the handle
; before running Python. Assume serialized operations and a monotonic clock.
(declare-const armed Bool)
(declare-const count Int)
(declare-const early Bool)
(declare-const now Int)
(declare-const deadline Int)
(declare-const wake Bool) ; false denotes cancellation or close
(define-fun invariant ((a Bool) (c Int) (e Bool)) Bool
  (and (<= 0 c) (<= c 1) (=> a (= c 0)) (not e)))
(define-fun deliver () Bool (and armed wake (>= now deadline)))
(define-fun next-armed () Bool (and armed wake (not deliver)))
(define-fun next-count () Int (+ count (ite deliver 1 0)))
(define-fun next-early () Bool (or early (and deliver (< now deadline))))
(push)
; Base case and inductive step. Thus the property holds at every finite
; prefix, for any order of wakes, cancels, and closes.
(assert (or (not (invariant true 0 false))
            (and (invariant armed count early)
                 (not (invariant next-armed next-count next-early)))))
(check-sat)
(pop)

; sock_sendall retains a byte view. Initially sent=0, and view[sent:] is
; exactly the remaining suffix. A successful send consumes a prefix of it.
(declare-const total Int)
(declare-const sent Int)
(declare-const n Int)
(define-fun remaining () Int (- total sent))
(define-fun after () Int (+ sent n))
(assert (and (<= 0 sent) (<= sent total) (<= 0 n) (<= n remaining)))
(assert (or (< after sent) (> after total)
            (distinct (= after total) (= n remaining))
            (and (> n 0) (>= (- total after) remaining))))
(check-sat)
