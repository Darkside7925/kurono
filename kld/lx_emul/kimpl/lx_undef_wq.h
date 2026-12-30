// Force-include for kernel/workqueue.c when it is compiled into a container.
//
// No sysfs in the container: with CONFIG_SYSFS undefined the whole wq_sysfs
// block (workqueue attributes, subsys_virtual_register, kobject_uevent, the
// sscanf/strncasecmp attribute parsers, cpumask_parse) compiles out. struct
// workqueue_struct is private to workqueue.c, so this view cannot disagree
// with another translation unit, and drivers only ever see its pointer.
//
// This is a build-time view choice, not a source patch.

#undef CONFIG_SYSFS

// end of file.
