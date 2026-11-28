/*
 * Copyright (C) 2026 Venkata Atchuta Bheemeswara Sarma Darbha
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; version 2.1 only. with the special
 * exception on linking described in file LICENSE.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 */

#include "libxl_internal.h"

static int libxl__device_gpu_setdefault(libxl__gc *gc, uint32_t domid,
                                        libxl_device_gpu *gpu, bool hotplug)
{
    return libxl__resolve_domid(gc, gpu->backend_domname, &gpu->backend_domid);
}

static int libxl__device_from_gpu(libxl__gc *gc, uint32_t domid,
                                  libxl_device_gpu *gpu,
                                  libxl__device *device)
{
    device->backend_devid   = gpu->devid;
    device->backend_domid   = gpu->backend_domid;
    device->devid           = gpu->devid;
    device->domid           = domid;

    device->backend_kind    = LIBXL__DEVICE_KIND_GPU;
    device->kind            = LIBXL__DEVICE_KIND_GPU;

    return 0;
}

static int libxl__set_xenstore_gpu(libxl__gc *gc, uint32_t domid,
                                   libxl_device_gpu *gpu,
                                   flexarray_t *back, flexarray_t *front,
                                   flexarray_t *ro_front)
{
    flexarray_append_pair(back, "irq", GCSPRINTF("%u", gpu->irq));
    flexarray_append_pair(back, "base", GCSPRINTF("%#"PRIx64, gpu->base));

    return 0;
}

static int libxl__gpu_from_xenstore(libxl__gc *gc, const char *libxl_path,
                                    libxl_devid devid,
                                    libxl_device_gpu *gpu)
{
    const char *be_path, *tmp = NULL;
    int rc;

    gpu->devid = devid;

    rc = libxl__xs_read_mandatory(gc, XBT_NULL,
                                  GCSPRINTF("%s/backend", libxl_path),
                                  &be_path);
    if (rc) goto out;

    rc = libxl__backendpath_parse_domid(gc, be_path, &gpu->backend_domid);
    if (rc) goto out;

    rc = libxl__xs_read_checked(gc, XBT_NULL,
                                GCSPRINTF("%s/irq", be_path), &tmp);
    if (rc) goto out;

    if (tmp) {
        gpu->irq = strtoul(tmp, NULL, 0);
    }

    tmp = NULL;
    rc = libxl__xs_read_checked(gc, XBT_NULL,
                                GCSPRINTF("%s/base", be_path), &tmp);
    if (rc) goto out;

    if (tmp) {
        gpu->base = strtoul(tmp, NULL, 0);
    }

out:
    return rc;
}

static int libxl__device_gpu_dm_needed(void *e, unsigned domid)
{
    return 1;
}

static LIBXL_DEFINE_UPDATE_DEVID(gpu)

#define libxl__add_gpus NULL
#define libxl_device_gpu_compare NULL

DEFINE_DEVICE_TYPE_STRUCT(gpu, GPU, gpus,
    .set_xenstore_config = (device_set_xenstore_config_fn_t)
                           libxl__set_xenstore_gpu,
    .from_xenstore = (device_from_xenstore_fn_t)libxl__gpu_from_xenstore,
    .dm_needed = libxl__device_gpu_dm_needed,
    .skip_attach = 1
);

/*
 * Local variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
