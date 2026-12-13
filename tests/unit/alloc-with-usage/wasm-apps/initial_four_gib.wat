;; Copyright (C) 2026 WAMR Community.  All rights reserved.
;; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

(module
  (memory (export "memory") 65536 65536)
  (func (export "load32") (param i32) (result i32)
    (i32.load (local.get 0)))
  (func (export "store32") (param i32 i32)
    (i32.store (local.get 0) (local.get 1))))
