#pragma once
#include <stdint.h>

typedef void  MonoDomain;
typedef void  MonoAssembly;
typedef void  MonoImage;
typedef void  MonoClass;
typedef void  MonoMethod;
typedef void  MonoProperty;
typedef void  MonoObject;
typedef void  MonoString;

struct overlay_args {
    uint64_t usleep_fn;
    uint64_t pthread_create_fn;
    uint64_t mprotect_fn;

    uint64_t mono_get_root_domain;
    uint64_t mono_thread_attach;
    uint64_t mono_domain_assembly_open;
    uint64_t mono_assembly_get_image;
    uint64_t mono_class_from_name;
    uint64_t mono_class_get_method_from_name;
    uint64_t mono_class_get_property_from_name;
    uint64_t mono_property_get_get_method;
    uint64_t mono_property_get_set_method;
    uint64_t mono_compile_method;
    uint64_t mono_runtime_invoke;
    uint64_t mono_runtime_object_init;
    uint64_t mono_object_new;
    uint64_t mono_string_new;

    volatile int      quit;
    volatile int      stage;
    char              text[64];

    volatile int      menu_visible;
    char              menu_text[512];

    volatile uint32_t heartbeat;
};
