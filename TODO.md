# TODO

## 0.2.0

- Drop the glibc 2.38 floor on the Linux binary so release assets load on Ubuntu 22.04 / Debian 12 / RHEL 9. `parse_uint()` is the only caller of `strtoul`, which GCC redirects to `__isoc23_strtoul@GLIBC_2.38`; parsing the digits directly (the function already rejects the whitespace and sign prefixes `strtoul` accepts) brings the floor down to 2.34, set by `dlopen`. Verify with `readelf -V bin/linux/gpudone`.
