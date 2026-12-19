// Android scoped-storage shim (safshim.c): exported for LuaJIT FFI.
// const char *ko_saf_register(int fd, const char *name);
cdecl_func(ko_saf_register)
// int ko_saf_init(void *vm, void *activity);
cdecl_func(ko_saf_init)
// int ko_saf_open(const char *path);
cdecl_func(ko_saf_open)
// int ko_saf_preopen(const char *path);
cdecl_func(ko_saf_preopen)
// void ko_saf_preopen_clear(void);
cdecl_func(ko_saf_preopen_clear)
// int ko_saf_open_flags(const char *path, int flags);
cdecl_func(ko_saf_open_flags)
// int ko_saf_remove(const char *path, int mode);
cdecl_func(ko_saf_remove)
// int ko_saf_rename(const char *from, const char *to);
cdecl_func(ko_saf_rename)
// int ko_saf_mkdir(const char *path);
cdecl_func(ko_saf_mkdir)
