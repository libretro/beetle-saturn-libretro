/* objc/runtime.h: what rhi/rhi_metal.c uses of the Objective-C runtime, for
 * the stand-in of tools/rhi/host_metal.c. */
#ifndef RHI_HOST_OBJC_RUNTIME_H
#define RHI_HOST_OBJC_RUNTIME_H
typedef struct objc_object *id;
typedef struct objc_selector *SEL;
typedef struct objc_class *Class;
SEL sel_registerName(const char *name);
Class objc_getClass(const char *name);
#endif
