#pragma once
typedef int ffi_type;
typedef struct ffi_closure ffi_closure;
typedef struct { int abi; unsigned nargs; ffi_type **arg_types; ffi_type *rtype; unsigned bytes; unsigned flags; } ffi_cif;
