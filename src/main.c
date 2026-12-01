/*
 * Copyright 2014 Michael Müller for Pipelight
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#define COBJMACROS

#include <stdarg.h>
#include <limits.h>
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "objbase.h"
#include "d3d9.h"
#include "physicalmonitorenumerationapi.h"
#include "lowlevelmonitorconfigurationapi.h"
#include "highlevelmonitorconfigurationapi.h"
#include "initguid.h"
#include "dxva2api.h"
#include "dxvahd.h"
#include "dxva.h"

#include "wine/debug.h"

#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(dxva2);

#define D3DFMT_NV12 MAKEFOURCC('N','V','1','2')
#define D3DFMT_P010 MAKEFOURCC('P','0','1','0')

static struct dxva2_decoder_profile supported_profiles[DXVA2_MAX_DECODER_PROFILES];
static UINT supported_profiles_count;
static RTL_RUN_ONCE supported_profiles_once = RTL_RUN_ONCE_INIT;

static DWORD WINAPI query_supported_profiles( RTL_RUN_ONCE *once, void *param, void **context )
{
    struct query_decoder_profiles_params params;

    params.profiles = supported_profiles;
    params.capacity = ARRAY_SIZE(supported_profiles);
    params.count = 0;

    DXVA2_CALL( query_decoder_profiles, &params );
    supported_profiles_count = params.count;

    TRACE( "Found %u usable hardware decoder profile(s).\n", supported_profiles_count );

    return TRUE;
}

static void ensure_supported_profiles( void )
{
    RtlRunOnceExecuteOnce( &supported_profiles_once, query_supported_profiles, NULL, NULL );
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, void *reserved )
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls( instance );
        if (__wine_init_unix_call())
            WARN( "Failed to load dxva2 unix library, hardware decode won't be available.\n" );
        break;
    }
    return TRUE;
}

enum device_handle_flags
{
    HANDLE_FLAG_OPEN = 0x1,
    HANDLE_FLAG_INVALID = 0x2,
};

struct device_handle
{
    unsigned int flags;
    IDirect3DStateBlock9 *state_block;
};

struct device_manager
{
    IDirect3DDeviceManager9 IDirect3DDeviceManager9_iface;
    IDirectXVideoProcessorService IDirectXVideoProcessorService_iface;
    IDirectXVideoDecoderService IDirectXVideoDecoderService_iface;
    LONG refcount;

    IDirect3DDevice9 *device;
    UINT token;

    struct device_handle *handles;
    size_t count;
    size_t capacity;

    HANDLE locking_handle;

    CRITICAL_SECTION cs;
    CONDITION_VARIABLE lock;
};

struct video_processor
{
    IDirectXVideoProcessor IDirectXVideoProcessor_iface;
    LONG refcount;

    IDirectXVideoProcessorService *service;
    GUID device;
    DXVA2_VideoDesc video_desc;
    D3DFORMAT rt_format;
    unsigned int max_substreams;
};

static BOOL dxva_array_reserve(void **elements, size_t *capacity, size_t count, size_t size)
{
    size_t new_capacity, max_capacity;
    void *new_elements;

    if (count <= *capacity)
        return TRUE;

    max_capacity = ~(SIZE_T)0 / size;
    if (count > max_capacity)
        return FALSE;

    new_capacity = max(4, *capacity);
    while (new_capacity < count && new_capacity <= max_capacity / 2)
        new_capacity *= 2;
    if (new_capacity < count)
        new_capacity = max_capacity;

    if (!(new_elements = realloc(*elements, new_capacity * size)))
        return FALSE;

    *elements = new_elements;
    *capacity = new_capacity;

    return TRUE;
}

static struct device_manager *impl_from_IDirect3DDeviceManager9(IDirect3DDeviceManager9 *iface)
{
    return CONTAINING_RECORD(iface, struct device_manager, IDirect3DDeviceManager9_iface);
}

static struct device_manager *impl_from_IDirectXVideoProcessorService(IDirectXVideoProcessorService *iface)
{
    return CONTAINING_RECORD(iface, struct device_manager, IDirectXVideoProcessorService_iface);
}

static struct device_manager *impl_from_IDirectXVideoDecoderService(IDirectXVideoDecoderService *iface)
{
    return CONTAINING_RECORD(iface, struct device_manager, IDirectXVideoDecoderService_iface);
}

static struct video_processor *impl_from_IDirectXVideoProcessor(IDirectXVideoProcessor *iface)
{
    return CONTAINING_RECORD(iface, struct video_processor, IDirectXVideoProcessor_iface);
}

static const DXVA2_VideoProcessorCaps software_processor_caps =
{
    .DeviceCaps = DXVA2_VPDev_SoftwareDevice,
    .InputPool = D3DPOOL_SYSTEMMEM,
    .VideoProcessorOperations = DXVA2_VideoProcess_PlanarAlpha | DXVA2_VideoProcess_YUV2RGB |
            DXVA2_VideoProcess_StretchX | DXVA2_VideoProcess_StretchY | DXVA2_VideoProcess_SubRects |
            DXVA2_VideoProcess_SubStreams | DXVA2_VideoProcess_SubStreamsExtended | DXVA2_VideoProcess_YUV2RGBExtended,
};

static const DXVA2_VideoProcessorCaps progressive_processor_caps =
{
    .DeviceCaps = DXVA2_VPDev_HardwareDevice,
    .InputPool = D3DPOOL_DEFAULT,
    .ProcAmpControlCaps = DXVA2_ProcAmp_Brightness | DXVA2_ProcAmp_Contrast | DXVA2_ProcAmp_Hue |
            DXVA2_ProcAmp_Saturation,
    .VideoProcessorOperations = DXVA2_VideoProcess_YUV2RGB | DXVA2_VideoProcess_StretchX | DXVA2_VideoProcess_StretchY,
};

static HRESULT dxva2_procamp_range(UINT cap, DXVA2_ValueRange *range)
{
    float min_value, max_value, default_value, step;

    if (!range)
        return E_POINTER;

    switch (cap)
    {
    case DXVA2_ProcAmp_Brightness:
        min_value = -100.0f;
        max_value = 100.0f;
        default_value = 0.0f;
        step = 1.0f;
        break;
    case DXVA2_ProcAmp_Contrast:
    case DXVA2_ProcAmp_Saturation:
        min_value = 0.0f;
        max_value = 2.0f;
        default_value = 1.0f;
        step = 0.01f;
        break;
    case DXVA2_ProcAmp_Hue:
        min_value = -180.0f;
        max_value = 180.0f;
        default_value = 0.0f;
        step = 1.0f;
        break;
    default:
        return E_INVALIDARG;
    }

    range->MinValue = DXVA2FloatToFixed(min_value);
    range->MaxValue = DXVA2FloatToFixed(max_value);
    range->DefaultValue = DXVA2FloatToFixed(default_value);
    range->StepSize = DXVA2FloatToFixed(step);
    return S_OK;
}

static HRESULT WINAPI video_processor_QueryInterface(IDirectXVideoProcessor *iface, REFIID riid, void **obj)
{
    if (IsEqualIID(riid, &IID_IDirectXVideoProcessor) ||
            IsEqualIID(riid, &IID_IUnknown))
    {
        *obj = iface;
        IDirectXVideoProcessor_AddRef(iface);
        return S_OK;
    }

    WARN("Unsupported interface %s.\n", debugstr_guid(riid));
    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI video_processor_AddRef(IDirectXVideoProcessor *iface)
{
    struct video_processor *processor = impl_from_IDirectXVideoProcessor(iface);
    ULONG refcount = InterlockedIncrement(&processor->refcount);

    TRACE("%p, refcount %lu.\n", iface, refcount);

    return refcount;
}

static ULONG WINAPI video_processor_Release(IDirectXVideoProcessor *iface)
{
    struct video_processor *processor = impl_from_IDirectXVideoProcessor(iface);
    ULONG refcount = InterlockedDecrement(&processor->refcount);

    TRACE("%p, refcount %lu.\n", iface, refcount);

    if (!refcount)
    {
        IDirectXVideoProcessorService_Release(processor->service);
        free(processor);
    }

    return refcount;
}

static HRESULT WINAPI video_processor_GetVideoProcessorService(IDirectXVideoProcessor *iface,
        IDirectXVideoProcessorService **service)
{
    struct video_processor *processor = impl_from_IDirectXVideoProcessor(iface);

    TRACE("%p, %p.\n", iface, service);

    *service = processor->service;
    IDirectXVideoProcessorService_AddRef(*service);

    return S_OK;
}

static HRESULT WINAPI video_processor_GetCreationParameters(IDirectXVideoProcessor *iface,
        GUID *device, DXVA2_VideoDesc *video_desc, D3DFORMAT *rt_format, UINT *max_substreams)
{
    struct video_processor *processor = impl_from_IDirectXVideoProcessor(iface);

    TRACE("%p, %p, %p, %p, %p.\n", iface, device, video_desc, rt_format, max_substreams);

    if (!device && !video_desc && !rt_format && !max_substreams)
        return E_INVALIDARG;

    if (device)
        *device = processor->device;
    if (video_desc)
        *video_desc = processor->video_desc;
    if (rt_format)
        *rt_format = processor->rt_format;
    if (max_substreams)
        *max_substreams = processor->max_substreams;

    return S_OK;
}

static HRESULT WINAPI video_processor_GetVideoProcessorCaps(IDirectXVideoProcessor *iface,
        DXVA2_VideoProcessorCaps *caps)
{
    struct video_processor *processor = impl_from_IDirectXVideoProcessor(iface);

    TRACE("%p, %p.\n", iface, caps);

    if (IsEqualGUID(&processor->device, &DXVA2_VideoProcSoftwareDevice))
    {
        *caps = software_processor_caps;
    }
    else if (IsEqualGUID(&processor->device, &DXVA2_VideoProcProgressiveDevice))
    {
        *caps = progressive_processor_caps;
    }
    else
    {
        FIXME("Unsupported device %s.\n", debugstr_guid(&processor->device));
        return E_FAIL;
    }

    return S_OK;
}

static HRESULT WINAPI video_processor_GetProcAmpRange(IDirectXVideoProcessor *iface, UINT cap, DXVA2_ValueRange *range)
{
    HRESULT hr;

    TRACE("%p, %u, %p.\n", iface, cap, range);

    hr = dxva2_procamp_range(cap, range);
    if (FAILED(hr))
        FIXME("Unsupported ProcAmp cap %#x.\n", cap);
    return hr;
}

static HRESULT WINAPI video_processor_GetFilterPropertyRange(IDirectXVideoProcessor *iface, UINT setting,
        DXVA2_ValueRange *range)
{
    FIXME("%p, %u, %p.\n", iface, setting, range);

    return E_NOTIMPL;
}

static BOOL intersect_rect(RECT *dest, const RECT *src1, const RECT *src2)
{
    if (IsRectEmpty(src1) || IsRectEmpty(src2) ||
        (src1->left >= src2->right) || (src2->left >= src1->right) ||
        (src1->top >= src2->bottom) || (src2->top >= src1->bottom))
    {
        SetRectEmpty(dest);
        return FALSE;
    }
    dest->left   = max(src1->left, src2->left);
    dest->right  = min(src1->right, src2->right);
    dest->top    = max(src1->top, src2->top);
    dest->bottom = min(src1->bottom, src2->bottom);

    return TRUE;
}

static D3DCOLOR video_processor_get_background_color(const DXVA2_AYUVSample16 *ayuv)
{
    float y, cb, cr;
    BYTE r, g, b;

    y = (ayuv->Y >> 8) - 16;
    cb = (ayuv->Cb >> 8) - 128;
    cr = (ayuv->Cr >> 8) - 128;

    y = 255.0f * y / 219.0f;
    cb = 255.0f * cb / 224.0f;
    cr = 255.0f * cr / 224.0f;

    r = y + 1.402 * cr;
    g = y - 0.344 * cb - 0.714 * cr;
    b = y + 1.772 * cb;

    return D3DCOLOR_XRGB(r, g, b);
}

static HRESULT WINAPI video_processor_VideoProcessBlt(IDirectXVideoProcessor *iface, IDirect3DSurface9 *rt,
        const DXVA2_VideoProcessBltParams *params, const DXVA2_VideoSample *samples, UINT sample_count,
        HANDLE *complete_handle)
{
    IDirect3DDevice9 *device;
    unsigned int i;
    RECT dst_rect;
    HRESULT hr;

    TRACE("%p, %p, %p, %p, %u, %p.\n", iface, rt, params, samples, sample_count, complete_handle);

    if (!rt || !params || (!samples && sample_count))
        return E_INVALIDARG;

    if (params->BackgroundColor.Alpha != 0xffff)
        WARN("Background alpha %#x, continuing.\n", params->BackgroundColor.Alpha);

    if (FAILED(hr = IDirect3DSurface9_GetDevice(rt, &device)))
    {
        WARN("Failed to get surface device, hr %#lx.\n", hr);
        return hr;
    }

    IDirect3DDevice9_ColorFill(device, rt, &params->TargetRect, video_processor_get_background_color(&params->BackgroundColor));

    for (i = 0; i < sample_count; ++i)
    {
        dst_rect = params->TargetRect;

        if (!intersect_rect(&dst_rect, &dst_rect, &samples[i].DstRect))
            continue;

        if (FAILED(hr = IDirect3DDevice9_StretchRect(device, samples[i].SrcSurface, &samples[i].SrcRect,
                rt, &dst_rect, D3DTEXF_POINT)))
        {
            WARN("Failed to copy sample %u, hr %#lx.\n", i, hr);
        }
    }

    IDirect3DDevice9_Release(device);

    return S_OK;
}

static const IDirectXVideoProcessorVtbl video_processor_vtbl =
{
    video_processor_QueryInterface,
    video_processor_AddRef,
    video_processor_Release,
    video_processor_GetVideoProcessorService,
    video_processor_GetCreationParameters,
    video_processor_GetVideoProcessorCaps,
    video_processor_GetProcAmpRange,
    video_processor_GetFilterPropertyRange,
    video_processor_VideoProcessBlt,
};

static HRESULT WINAPI device_manager_processor_service_QueryInterface(IDirectXVideoProcessorService *iface,
        REFIID riid, void **obj)
{
    struct device_manager *manager = impl_from_IDirectXVideoProcessorService(iface);

    if (IsEqualIID(riid, &IID_IDirectXVideoProcessorService) ||
            IsEqualIID(riid, &IID_IDirectXVideoAccelerationService) ||
            IsEqualIID(riid, &IID_IUnknown))
    {
        *obj = iface;
    }
    else if (IsEqualIID(riid, &IID_IDirectXVideoDecoderService))
    {
        *obj = &manager->IDirectXVideoDecoderService_iface;
    }
    else
    {
        WARN("Unsupported interface %s.\n", debugstr_guid(riid));
        *obj = NULL;
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*obj);
    return S_OK;
}

static ULONG WINAPI device_manager_processor_service_AddRef(IDirectXVideoProcessorService *iface)
{
    struct device_manager *manager = impl_from_IDirectXVideoProcessorService(iface);
    return IDirect3DDeviceManager9_AddRef(&manager->IDirect3DDeviceManager9_iface);
}

static ULONG WINAPI device_manager_processor_service_Release(IDirectXVideoProcessorService *iface)
{
    struct device_manager *manager = impl_from_IDirectXVideoProcessorService(iface);
    return IDirect3DDeviceManager9_Release(&manager->IDirect3DDeviceManager9_iface);
}

static HRESULT WINAPI device_manager_processor_service_CreateSurface(IDirectXVideoProcessorService *iface,
        UINT width, UINT height, UINT backbuffers, D3DFORMAT format, D3DPOOL pool, DWORD usage, DWORD dxvaType,
        IDirect3DSurface9 **surfaces, HANDLE *shared_handle)
{
    struct device_manager *manager = impl_from_IDirectXVideoProcessorService(iface);
    unsigned int i, j;
    HRESULT hr;

    TRACE("%p, %u, %u, %u, %u, %u, %lu, %lu, %p, %p.\n", iface, width, height, backbuffers, format, pool, usage, dxvaType,
            surfaces, shared_handle);

    if (backbuffers >= UINT_MAX)
        return E_INVALIDARG;

    memset(surfaces, 0, (backbuffers + 1) * sizeof(*surfaces));

    for (i = 0; i < backbuffers + 1; ++i)
    {
        if (FAILED(hr = IDirect3DDevice9_CreateOffscreenPlainSurface(manager->device, width, height, format,
                pool, &surfaces[i], NULL)))
            break;
    }

    if (FAILED(hr))
    {
        for (j = 0; j < i; ++j)
        {
            if (surfaces[j])
            {
                IDirect3DSurface9_Release(surfaces[j]);
                surfaces[j] = NULL;
            }
        }
    }

    return hr;
}

static HRESULT WINAPI device_manager_processor_service_RegisterVideoProcessorSoftwareDevice(
        IDirectXVideoProcessorService *iface, void *callbacks)
{
    FIXME("%p, %p.\n", iface, callbacks);

    return E_NOTIMPL;
}

struct dxva_processor_device_desc
{
    const GUID *guid;
    const D3DFORMAT *input_formats;
};

static const D3DFORMAT software_processor_input_formats[] =
{
    D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_YUY2, 0
};

static const D3DFORMAT progressive_processor_input_formats[] =
{
    D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_YUY2, D3DFMT_NV12, 0
};

static const struct dxva_processor_device_desc processor_devices[] =
{
    { &DXVA2_VideoProcProgressiveDevice, progressive_processor_input_formats },
    { &DXVA2_VideoProcSoftwareDevice, software_processor_input_formats },
};

static BOOL dxva_is_supported_stream_format(const DXVA2_VideoDesc *video_desc, const D3DFORMAT *formats)
{
    while (*formats)
    {
        if (*formats == video_desc->Format) return TRUE;
        formats++;
    }

    return FALSE;
}

static HRESULT WINAPI device_manager_processor_service_GetVideoProcessorDeviceGuids(
        IDirectXVideoProcessorService *iface, const DXVA2_VideoDesc *video_desc, UINT *count, GUID **guids)
{
    unsigned int i;

    FIXME("%p, %p, %p, %p semi-stub.\n", iface, video_desc, count, guids);

    *count = 0;

    if (!(*guids = CoTaskMemAlloc(ARRAY_SIZE(processor_devices) * sizeof(**guids))))
        return E_OUTOFMEMORY;

    for (i = 0; i < ARRAY_SIZE(processor_devices); ++i)
    {
        if (dxva_is_supported_stream_format(video_desc, processor_devices[i].input_formats))
        {
            (*guids)[*count] = *processor_devices[i].guid;
            *count += 1;
        }
    }

    if (!*count)
    {
        CoTaskMemFree(*guids);
        *guids = NULL;
        return E_FAIL;
    }

    return S_OK;
}

static HRESULT WINAPI device_manager_processor_service_GetVideoProcessorRenderTargets(
        IDirectXVideoProcessorService *iface, REFGUID deviceguid, const DXVA2_VideoDesc *video_desc, UINT *count,
        D3DFORMAT **formats)
{
    TRACE("%p, %s, %p, %p, %p.\n", iface, debugstr_guid(deviceguid), video_desc, count, formats);

    if (IsEqualGUID(deviceguid, &DXVA2_VideoProcSoftwareDevice))
    {
        if (!dxva_is_supported_stream_format(video_desc, software_processor_input_formats))
        {
            WARN("Unsupported content format %#x.\n", video_desc->Format);
            return E_FAIL;
        }

        if (!(*formats = CoTaskMemAlloc(2 * sizeof(**formats))))
            return E_OUTOFMEMORY;

        *count = 2;
        (*formats)[0] = D3DFMT_X8R8G8B8;
        (*formats)[1] = D3DFMT_A8R8G8B8;

        return S_OK;
    }
    else if (IsEqualGUID(deviceguid, &DXVA2_VideoProcProgressiveDevice))
    {
        if (!dxva_is_supported_stream_format(video_desc, progressive_processor_input_formats))
        {
            WARN("Unsupported content format %#x.\n", video_desc->Format);
            return E_FAIL;
        }

        if (!(*formats = CoTaskMemAlloc(2 * sizeof(**formats))))
            return E_OUTOFMEMORY;

        *count = 2;
        (*formats)[0] = D3DFMT_X8R8G8B8;
        (*formats)[1] = D3DFMT_NV12;

        return S_OK;
    }
    else
        FIXME("Unsupported device %s.\n", debugstr_guid(deviceguid));

    return E_NOTIMPL;
}

static HRESULT WINAPI device_manager_processor_service_GetVideoProcessorSubStreamFormats(
        IDirectXVideoProcessorService *iface, REFGUID deviceguid, const DXVA2_VideoDesc *video_desc,
        D3DFORMAT rt_format, UINT *count, D3DFORMAT **formats)
{
    FIXME("%p, %s, %p, %u, %p, %p.\n", iface, debugstr_guid(deviceguid), video_desc, rt_format, count, formats);

    return E_NOTIMPL;
}

static HRESULT WINAPI device_manager_processor_service_GetVideoProcessorCaps(
        IDirectXVideoProcessorService *iface, REFGUID device, const DXVA2_VideoDesc *video_desc,
        D3DFORMAT rt_format, DXVA2_VideoProcessorCaps *caps)
{
    TRACE("%p, %s, %p, %u, %p.\n", iface, debugstr_guid(device), video_desc, rt_format, caps);

    if (IsEqualGUID(device, &DXVA2_VideoProcSoftwareDevice))
    {
        *caps = software_processor_caps;
    }
    else if (IsEqualGUID(device, &DXVA2_VideoProcProgressiveDevice))
    {
        *caps = progressive_processor_caps;
    }
    else
    {
        FIXME("Unrecognized device %s.\n", debugstr_guid(device));
        return E_NOTIMPL;
    }

    return S_OK;
}

static HRESULT WINAPI device_manager_processor_service_GetProcAmpRange(
        IDirectXVideoProcessorService *iface, REFGUID deviceguid, const DXVA2_VideoDesc *video_desc,
        D3DFORMAT rt_format, UINT ProcAmpCap, DXVA2_ValueRange *range)
{
    HRESULT hr;

    TRACE("%p, %s, %p, %u, %u, %p.\n", iface, debugstr_guid(deviceguid), video_desc, rt_format, ProcAmpCap, range);

    hr = dxva2_procamp_range(ProcAmpCap, range);
    if (FAILED(hr))
        FIXME("Unsupported ProcAmp cap %#x.\n", ProcAmpCap);
    return hr;
}

static HRESULT WINAPI device_manager_processor_service_GetFilterPropertyRange(
        IDirectXVideoProcessorService *iface, REFGUID deviceguid, const DXVA2_VideoDesc *video_desc,
        D3DFORMAT rt_format, UINT filter_setting, DXVA2_ValueRange *range)
{
    FIXME("%p, %s, %p, %d, %d, %p.\n", iface, debugstr_guid(deviceguid), video_desc, rt_format, filter_setting, range);

    return E_NOTIMPL;
}

static HRESULT WINAPI device_manager_processor_service_CreateVideoProcessor(IDirectXVideoProcessorService *iface,
        REFGUID device, const DXVA2_VideoDesc *video_desc, D3DFORMAT rt_format, UINT max_substreams,
        IDirectXVideoProcessor **processor)
{
    struct video_processor *object;

    TRACE("%p, %s, %p, %d, %u, %p.\n", iface, debugstr_guid(device), video_desc, rt_format, max_substreams,
            processor);

    /* FIXME: validate render target format */

    if (max_substreams >= 16)
    {
        WARN("Invalid substreams count %u.\n", max_substreams);
        return E_INVALIDARG;
    }

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    object->IDirectXVideoProcessor_iface.lpVtbl = &video_processor_vtbl;
    object->refcount = 1;
    object->service = iface;
    IDirectXVideoProcessorService_AddRef(object->service);
    object->device = *device;
    object->video_desc = *video_desc;
    object->rt_format = rt_format;
    object->max_substreams = max_substreams;

    *processor = &object->IDirectXVideoProcessor_iface;

    return S_OK;
}

static const IDirectXVideoProcessorServiceVtbl device_manager_processor_service_vtbl =
{
    device_manager_processor_service_QueryInterface,
    device_manager_processor_service_AddRef,
    device_manager_processor_service_Release,
    device_manager_processor_service_CreateSurface,
    device_manager_processor_service_RegisterVideoProcessorSoftwareDevice,
    device_manager_processor_service_GetVideoProcessorDeviceGuids,
    device_manager_processor_service_GetVideoProcessorRenderTargets,
    device_manager_processor_service_GetVideoProcessorSubStreamFormats,
    device_manager_processor_service_GetVideoProcessorCaps,
    device_manager_processor_service_GetProcAmpRange,
    device_manager_processor_service_GetFilterPropertyRange,
    device_manager_processor_service_CreateVideoProcessor,
};

static HRESULT WINAPI device_manager_decoder_service_QueryInterface(IDirectXVideoDecoderService *iface,
        REFIID riid, void **obj)
{
    if (IsEqualIID(riid, &IID_IDirectXVideoDecoderService) ||
            IsEqualIID(riid, &IID_IDirectXVideoAccelerationService) ||
            IsEqualIID(riid, &IID_IUnknown))
    {
        *obj = iface;
        IDirectXVideoDecoderService_AddRef(iface);
        return S_OK;
    }

    WARN("Unsupported interface %s.\n", debugstr_guid(riid));
    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI device_manager_decoder_service_AddRef(IDirectXVideoDecoderService *iface)
{
    struct device_manager *manager = impl_from_IDirectXVideoDecoderService(iface);
    return IDirect3DDeviceManager9_AddRef(&manager->IDirect3DDeviceManager9_iface);
}

static ULONG WINAPI device_manager_decoder_service_Release(IDirectXVideoDecoderService *iface)
{
    struct device_manager *manager = impl_from_IDirectXVideoDecoderService(iface);
    return IDirect3DDeviceManager9_Release(&manager->IDirect3DDeviceManager9_iface);
}

static HRESULT WINAPI device_manager_decoder_service_CreateSurface(IDirectXVideoDecoderService *iface,
        UINT width, UINT height, UINT backbuffers, D3DFORMAT format, D3DPOOL pool, DWORD usage, DWORD dxvaType,
        IDirect3DSurface9 **surfaces, HANDLE *shared_handle)
{
    struct device_manager *manager = impl_from_IDirectXVideoDecoderService(iface);
    unsigned int i, j;
    HRESULT hr;

    TRACE("%p, %u, %u, %u, %#x, %d, %ld, %ld, %p, %p.\n", iface, width, height, backbuffers, format, pool, usage,
            dxvaType, surfaces, shared_handle);

    if (backbuffers >= UINT_MAX)
        return E_INVALIDARG;

    memset(surfaces, 0, (backbuffers + 1) * sizeof(*surfaces));

    for (i = 0; i < backbuffers + 1; ++i)
    {
        if (FAILED(hr = IDirect3DDevice9_CreateOffscreenPlainSurface(manager->device, width, height, format,
                pool, &surfaces[i], NULL)))
            break;
    }

    if (FAILED(hr))
    {
        for (j = 0; j < i; ++j)
        {
            if (surfaces[j])
            {
                IDirect3DSurface9_Release(surfaces[j]);
                surfaces[j] = NULL;
            }
        }
    }

    return hr;
}

static HRESULT WINAPI device_manager_decoder_service_GetDecoderDeviceGuids(IDirectXVideoDecoderService *iface,
        UINT *count, GUID **guids)
{
    GUID *ret;
    UINT i, j, unique = 0;

    TRACE("%p, %p, %p.\n", iface, count, guids);

    if (!count || !guids) return E_INVALIDARG;

    ensure_supported_profiles();

    if (!supported_profiles_count)
    {
        *count = 0;
        *guids = NULL;
        return E_FAIL;
    }

    if (!(ret = CoTaskMemAlloc(supported_profiles_count * sizeof(*ret))))
        return E_OUTOFMEMORY;

    /* Multiple VA profiles can map to the same DXVA GUID (e.g. the H.264
     * baseline/main/high variants); report each GUID once. */
    for (i = 0; i < supported_profiles_count; ++i)
    {
        for (j = 0; j < unique; ++j)
        {
            if (IsEqualGUID(&ret[j], &supported_profiles[i].guid)) break;
        }
        if (j == unique)
            ret[unique++] = supported_profiles[i].guid;
    }

    *count = unique;
    *guids = ret;
    return S_OK;
}

static HRESULT WINAPI device_manager_decoder_service_GetDecoderRenderTargets(IDirectXVideoDecoderService *iface,
        REFGUID guid, UINT *count, D3DFORMAT **formats)
{
    D3DFORMAT *ret;
    UINT i;

    TRACE("%p, %s, %p, %p.\n", iface, debugstr_guid(guid), count, formats);

    if (!count || !formats) return E_INVALIDARG;

    ensure_supported_profiles();

    for (i = 0; i < supported_profiles_count; ++i)
    {
        if (!IsEqualGUID(&supported_profiles[i].guid, guid)) continue;

        if (!(ret = CoTaskMemAlloc(sizeof(*ret))))
            return E_OUTOFMEMORY;

        *ret = supported_profiles[i].bitdepth > 8 ? D3DFMT_P010 : D3DFMT_NV12;
        *count = 1;
        *formats = ret;
        return S_OK;
    }

    *count = 0;
    *formats = NULL;
    return E_FAIL;
}

static HRESULT WINAPI device_manager_decoder_service_GetDecoderConfigurations(IDirectXVideoDecoderService *iface,
        REFGUID guid, const DXVA2_VideoDesc *video_desc, void *reserved, UINT *count, DXVA2_ConfigPictureDecode **configs)
{
    DXVA2_ConfigPictureDecode *ret;
    BOOL found = FALSE;
    UINT i;

    TRACE("%p, %s, %p, %p, %p, %p.\n", iface, debugstr_guid(guid), video_desc, reserved, count, configs);

    if (!count || !configs) return E_INVALIDARG;

    ensure_supported_profiles();

    for (i = 0; i < supported_profiles_count; ++i)
    {
        if (IsEqualGUID(&supported_profiles[i].guid, guid))
        {
            found = TRUE;
            break;
        }
    }
    if (!found)
    {
        *count = 0;
        *configs = NULL;
        return E_FAIL;
    }

    if (!(ret = CoTaskMemAlloc(2 * sizeof(*ret))))
        return E_OUTOFMEMORY;

    memset(ret, 0, 2 * sizeof(*ret));
    /* Report both raw-bitstream slice-control modes and let the client pick.
     * FFmpeg-based DXVA2 consumers (which is what the Xiaomi app's codec
     * plugin embeds) require ConfigBitstreamRaw == 1 for every codec except
     * H.264, where they prefer 2; their HEVC implementation submits
     * short-format slice control either way, which is what our decode path
     * implements. */
    ret[0].guidConfigBitstreamEncryption = DXVA2_NoEncrypt;
    ret[0].guidConfigMBcontrolEncryption = DXVA2_NoEncrypt;
    ret[0].guidConfigResidDiffEncryption = DXVA2_NoEncrypt;
    ret[0].ConfigBitstreamRaw = 1;
    ret[0].ConfigMinRenderTargetBuffCount = 4;
    ret[1] = ret[0];
    ret[1].ConfigBitstreamRaw = 2;

    *count = 2;
    *configs = ret;
    return S_OK;
}

#define DXVA2_BUFFER_TYPE_COUNT (DXVA2_FilmGrainBuffer + 1)

struct decoder_buffer
{
    void *data;
    UINT size;
};

struct video_decoder
{
    IDirectXVideoDecoder IDirectXVideoDecoder_iface;
    LONG refcount;

    IDirectXVideoDecoderService *service;
    GUID guid;
    DXVA2_VideoDesc video_desc;
    DXVA2_ConfigPictureDecode config;

    IDirect3DSurface9 **surfaces;
    UINT surface_count;
    IDirect3DSurface9 *target;

    struct decoder_buffer buffers[DXVA2_BUFFER_TYPE_COUNT];

    UINT64 unix_context;
};

static struct video_decoder *impl_from_IDirectXVideoDecoder(IDirectXVideoDecoder *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IDirectXVideoDecoder_iface);
}

static HRESULT WINAPI video_decoder_QueryInterface(IDirectXVideoDecoder *iface, REFIID riid, void **obj)
{
    if (IsEqualIID(riid, &IID_IDirectXVideoDecoder) || IsEqualIID(riid, &IID_IUnknown))
    {
        *obj = iface;
        IDirectXVideoDecoder_AddRef(iface);
        return S_OK;
    }

    WARN("Unsupported interface %s.\n", debugstr_guid(riid));
    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI video_decoder_AddRef(IDirectXVideoDecoder *iface)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);
    ULONG refcount = InterlockedIncrement(&decoder->refcount);

    TRACE("%p, refcount %lu.\n", iface, refcount);

    return refcount;
}

static ULONG WINAPI video_decoder_Release(IDirectXVideoDecoder *iface)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);
    ULONG refcount = InterlockedDecrement(&decoder->refcount);
    unsigned int i;

    TRACE("%p, refcount %lu.\n", iface, refcount);

    if (!refcount)
    {
        struct decoder_destroy_params params = { decoder->unix_context };

        DXVA2_CALL(decoder_destroy, &params);

        for (i = 0; i < DXVA2_BUFFER_TYPE_COUNT; ++i)
            free(decoder->buffers[i].data);
        for (i = 0; i < decoder->surface_count; ++i)
            IDirect3DSurface9_Release(decoder->surfaces[i]);
        free(decoder->surfaces);

        IDirectXVideoDecoderService_Release(decoder->service);
        free(decoder);
    }

    return refcount;
}

static HRESULT WINAPI video_decoder_GetVideoDecoderService(IDirectXVideoDecoder *iface,
        IDirectXVideoDecoderService **service)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);

    TRACE("%p, %p.\n", iface, service);

    *service = decoder->service;
    IDirectXVideoDecoderService_AddRef(*service);

    return S_OK;
}

static HRESULT WINAPI video_decoder_GetCreationParameters(IDirectXVideoDecoder *iface, GUID *guid,
        DXVA2_VideoDesc *video_desc, DXVA2_ConfigPictureDecode *config, IDirect3DSurface9 ***surfaces,
        UINT *surface_count)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);
    IDirect3DSurface9 **ret;
    unsigned int i;

    TRACE("%p, %p, %p, %p, %p, %p.\n", iface, guid, video_desc, config, surfaces, surface_count);

    if (!(ret = CoTaskMemAlloc(decoder->surface_count * sizeof(*ret))))
        return E_OUTOFMEMORY;

    for (i = 0; i < decoder->surface_count; ++i)
    {
        ret[i] = decoder->surfaces[i];
        IDirect3DSurface9_AddRef(ret[i]);
    }

    *guid = decoder->guid;
    *video_desc = decoder->video_desc;
    *config = decoder->config;
    *surfaces = ret;
    *surface_count = decoder->surface_count;

    return S_OK;
}

static const UINT decoder_buffer_sizes[DXVA2_BUFFER_TYPE_COUNT] =
{
    [DXVA2_PictureParametersBufferType] = sizeof(DXVA_PicParams_HEVC),
    [DXVA2_MacroBlockControlBufferType] = 4096,
    [DXVA2_ResidualDifferenceBufferType] = 4096,
    [DXVA2_DeblockingControlBufferType] = 4096,
    [DXVA2_InverseQuantizationMatrixBufferType] = sizeof(DXVA_Qmatrix_HEVC),
    [DXVA2_SliceControlBufferType] = 256 * sizeof(DXVA_Slice_HEVC_Short),
    [DXVA2_BitStreamDateBufferType] = 4 * 1024 * 1024,
    [DXVA2_MotionVectorBuffer] = 4096,
    [DXVA2_FilmGrainBuffer] = 4096,
};

static HRESULT WINAPI video_decoder_GetBuffer(IDirectXVideoDecoder *iface, UINT type, void **buffer, UINT *size)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);

    TRACE("%p, %u, %p, %p.\n", iface, type, buffer, size);

    if (type >= DXVA2_BUFFER_TYPE_COUNT)
        return E_INVALIDARG;

    if (!decoder->buffers[type].data && !(decoder->buffers[type].data = malloc(decoder_buffer_sizes[type])))
        return E_OUTOFMEMORY;

    decoder->buffers[type].size = decoder_buffer_sizes[type];
    *buffer = decoder->buffers[type].data;
    *size = decoder->buffers[type].size;

    return S_OK;
}

static HRESULT WINAPI video_decoder_ReleaseBuffer(IDirectXVideoDecoder *iface, UINT type)
{
    TRACE("%p, %u.\n", iface, type);

    if (type >= DXVA2_BUFFER_TYPE_COUNT)
        return E_INVALIDARG;

    return S_OK;
}

static HRESULT WINAPI video_decoder_BeginFrame(IDirectXVideoDecoder *iface, IDirect3DSurface9 *target, void *pvpp_data)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);

    TRACE("%p, %p, %p.\n", iface, target, pvpp_data);

    decoder->target = target;

    return S_OK;
}

static HRESULT WINAPI video_decoder_EndFrame(IDirectXVideoDecoder *iface, HANDLE *handle_complete)
{
    TRACE("%p, %p.\n", iface, handle_complete);

    if (handle_complete)
        *handle_complete = (HANDLE)1;

    return S_OK;
}

static const DXVA2_DecodeBufferDesc *find_buffer_desc(const DXVA2_DecodeExecuteParams *params, DWORD type)
{
    UINT i;

    for (i = 0; i < params->NumCompBuffers; ++i)
        if (params->pCompressedBuffers[i].CompressedBufferType == type)
            return &params->pCompressedBuffers[i];

    return NULL;
}

struct nv12_frame
{
    IDirect3DSurface9 *surface;
    UINT width;
    UINT height;
    UINT pitch;
    UINT size;
    BYTE *data;
};

static struct nv12_frame nv12_frames[64];
static CRITICAL_SECTION nv12_cs;
static INIT_ONCE nv12_once = INIT_ONCE_STATIC_INIT;
/* Coded luma size from the last HEVC picture parameters. The D3D9 decode
 * surface is often taller (macroblock / CTB padding). Present must crop to
 * this rectangle or the padded black rows become a letterbox on Deck. */
static UINT nv12_active_w;
static UINT nv12_active_h;

static BOOL CALLBACK nv12_cs_init(INIT_ONCE *once, void *param, void **context)
{
    InitializeCriticalSection(&nv12_cs);
    return TRUE;
}

static void nv12_store_frame(IDirect3DSurface9 *surface, const BYTE *src, UINT pitch, UINT width, UINT height)
{
    UINT size, i;
    struct nv12_frame *slot = NULL;

    if (!surface || !src || !pitch || !width || !height || (height & 1))
        return;

    size = pitch * height + pitch * (height / 2);
    InitOnceExecuteOnce(&nv12_once, nv12_cs_init, NULL, NULL);
    EnterCriticalSection(&nv12_cs);

    for (i = 0; i < ARRAY_SIZE(nv12_frames); ++i)
    {
        if (nv12_frames[i].surface == surface)
        {
            slot = &nv12_frames[i];
            break;
        }
    }
    if (!slot)
    {
        for (i = 0; i < ARRAY_SIZE(nv12_frames); ++i)
        {
            if (!nv12_frames[i].surface)
            {
                slot = &nv12_frames[i];
                break;
            }
        }
    }
    if (slot)
    {
        if (slot->size < size)
        {
            BYTE *data = realloc(slot->data, size);

            if (!data)
            {
                LeaveCriticalSection(&nv12_cs);
                return;
            }
            slot->data = data;
            slot->size = size;
        }
        memcpy(slot->data, src, size);
        slot->surface = surface;
        slot->width = width;
        slot->height = height;
        slot->pitch = pitch;
    }

    LeaveCriticalSection(&nv12_cs);
}

static HRESULT WINAPI video_decoder_Execute(IDirectXVideoDecoder *iface, const DXVA2_DecodeExecuteParams *params)
{
    struct video_decoder *decoder = impl_from_IDirectXVideoDecoder(iface);
    const DXVA2_DecodeBufferDesc *pic_desc, *iq_desc, *slice_desc, *bitstream_desc;
    struct decoder_decode_params decode_params = { 0 };
    D3DLOCKED_RECT locked;
    D3DSURFACE_DESC surface_desc;
    UINT target_index = UINT_MAX;
    unsigned int i;
    HRESULT hr;

    TRACE("%p, %p.\n", iface, params);

    if (!decoder->target)
        return E_FAIL;

    if (!(pic_desc = find_buffer_desc(params, DXVA2_PictureParametersBufferType)))
    {
        WARN("Missing picture parameters buffer.\n");
        return E_FAIL;
    }
    if (!(slice_desc = find_buffer_desc(params, DXVA2_SliceControlBufferType)))
    {
        WARN("Missing slice control buffer.\n");
        return E_FAIL;
    }
    if (!(bitstream_desc = find_buffer_desc(params, DXVA2_BitStreamDateBufferType)))
    {
        WARN("Missing bitstream buffer.\n");
        return E_FAIL;
    }
    iq_desc = find_buffer_desc(params, DXVA2_InverseQuantizationMatrixBufferType);

    for (i = 0; i < decoder->surface_count; ++i)
    {
        if (decoder->surfaces[i] == decoder->target)
        {
            target_index = i;
            break;
        }
    }
    if (target_index == UINT_MAX)
    {
        WARN("Target surface %p is not one of the decoder's surfaces.\n", decoder->target);
        return E_FAIL;
    }

    /* Apps often allocate decode surfaces taller than the display height
     * (e.g. padded to a macroblock/alignment boundary of their own choosing,
     * independent of what the SPS's coded dimensions - in video_desc - say).
     * Fill however many rows the real surface has, not what video_desc claims,
     * or anything below the decoded picture is left as stale/uninitialized
     * surface memory. */
    if (FAILED(hr = IDirect3DSurface9_GetDesc(decoder->target, &surface_desc)))
    {
        WARN("Failed to get target surface description, hr %#lx.\n", hr);
        return hr;
    }

    if (FAILED(hr = IDirect3DSurface9_LockRect(decoder->target, &locked, NULL, D3DLOCK_DISCARD)))
    {
        WARN("Failed to lock target surface, hr %#lx.\n", hr);
        return hr;
    }

    decode_params.context = decoder->unix_context;
    decode_params.target_surface_index = target_index;
    decode_params.pic_params = (BYTE *)decoder->buffers[DXVA2_PictureParametersBufferType].data + pic_desc->DataOffset;
    decode_params.pic_params_size = pic_desc->DataSize;
    if (iq_desc)
    {
        decode_params.qmatrix = (BYTE *)decoder->buffers[DXVA2_InverseQuantizationMatrixBufferType].data + iq_desc->DataOffset;
        decode_params.qmatrix_size = iq_desc->DataSize;
    }
    decode_params.slice_control = (BYTE *)decoder->buffers[DXVA2_SliceControlBufferType].data + slice_desc->DataOffset;
    decode_params.slice_count = slice_desc->DataSize / sizeof(DXVA_Slice_HEVC_Short);
    decode_params.bitstream = (BYTE *)decoder->buffers[DXVA2_BitStreamDateBufferType].data + bitstream_desc->DataOffset;
    decode_params.bitstream_size = bitstream_desc->DataSize;
    decode_params.output = locked.pBits;
    decode_params.output_stride = locked.Pitch;
    decode_params.output_height = surface_desc.Height;

    hr = SUCCEEDED(DXVA2_CALL(decoder_decode_frame, &decode_params)) ? S_OK : E_FAIL;

    if (SUCCEEDED(hr) && locked.pBits)
    {
        static LONG luma_logged;
        static LONG active_logged;
        const BYTE *row = locked.pBits;
        unsigned int sum = 0, i, samples = min(locked.Pitch, 256);
        const DXVA_PicParams_HEVC *pic =
                (const DXVA_PicParams_HEVC *)((BYTE *)decoder->buffers[DXVA2_PictureParametersBufferType].data
                        + pic_desc->DataOffset);
        UINT min_cb = 1u << (pic->log2_min_luma_coding_block_size_minus3 + 3);
        UINT active_w = (UINT)pic->PicWidthInMinCbsY * min_cb;
        UINT active_h = (UINT)pic->PicHeightInMinCbsY * min_cb;

        if (active_w >= 16 && active_h >= 16 &&
                active_w <= surface_desc.Width && active_h <= surface_desc.Height)
        {
            if (nv12_active_w != active_w || nv12_active_h != active_h)
            {
                nv12_active_w = active_w;
                nv12_active_h = active_h;
                if (InterlockedIncrement(&active_logged) <= 8)
                    WARN("decode active %ux%u surface %ux%u.\n",
                            active_w, active_h, surface_desc.Width, surface_desc.Height);
            }
        }

        if (InterlockedCompareExchange(&luma_logged, 1, 0) == 0)
        {
            for (i = 0; i < samples; ++i)
                sum += row[i];
            WARN("First decoded row sum %u, stride %u, height %u.\n", sum, locked.Pitch, surface_desc.Height);
        }
        if (locked.Pitch > 0)
            nv12_store_frame(decoder->target, locked.pBits, locked.Pitch, surface_desc.Width, surface_desc.Height);
    }

    IDirect3DSurface9_UnlockRect(decoder->target);

    return hr;
}

static const IDirectXVideoDecoderVtbl video_decoder_vtbl =
{
    video_decoder_QueryInterface,
    video_decoder_AddRef,
    video_decoder_Release,
    video_decoder_GetVideoDecoderService,
    video_decoder_GetCreationParameters,
    video_decoder_GetBuffer,
    video_decoder_ReleaseBuffer,
    video_decoder_BeginFrame,
    video_decoder_EndFrame,
    video_decoder_Execute,
};

static HRESULT WINAPI device_manager_decoder_service_CreateVideoDecoder(IDirectXVideoDecoderService *iface,
        REFGUID guid, const DXVA2_VideoDesc *video_desc, const DXVA2_ConfigPictureDecode *config, IDirect3DSurface9 **rts,
        UINT num_surfaces, IDirectXVideoDecoder **decoder)
{
    struct decoder_create_params create_params = { 0 };
    struct video_decoder *object;
    unsigned int i;

    TRACE("%p, %s, %p, %p, %p, %u, %p.\n", iface, debugstr_guid(guid), video_desc, config, rts, num_surfaces,
            decoder);

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    if (!(object->surfaces = calloc(num_surfaces, sizeof(*object->surfaces))))
    {
        free(object);
        return E_OUTOFMEMORY;
    }

    create_params.guid = *guid;
    create_params.width = video_desc->SampleWidth;
    create_params.height = video_desc->SampleHeight;
    create_params.surface_count = num_surfaces;

    if (FAILED(DXVA2_CALL(decoder_create, &create_params)) || !create_params.context)
    {
        WARN("Failed to create hardware decode context for %s.\n", debugstr_guid(guid));
        free(object->surfaces);
        free(object);
        return E_FAIL;
    }

    object->IDirectXVideoDecoder_iface.lpVtbl = &video_decoder_vtbl;
    object->refcount = 1;
    object->service = iface;
    IDirectXVideoDecoderService_AddRef(object->service);
    object->guid = *guid;
    object->video_desc = *video_desc;
    object->config = *config;
    object->surface_count = num_surfaces;
    object->unix_context = create_params.context;

    for (i = 0; i < num_surfaces; ++i)
    {
        object->surfaces[i] = rts[i];
        IDirect3DSurface9_AddRef(object->surfaces[i]);
    }

    *decoder = &object->IDirectXVideoDecoder_iface;

    return S_OK;
}

static const IDirectXVideoDecoderServiceVtbl device_manager_decoder_service_vtbl =
{
    device_manager_decoder_service_QueryInterface,
    device_manager_decoder_service_AddRef,
    device_manager_decoder_service_Release,
    device_manager_decoder_service_CreateSurface,
    device_manager_decoder_service_GetDecoderDeviceGuids,
    device_manager_decoder_service_GetDecoderRenderTargets,
    device_manager_decoder_service_GetDecoderConfigurations,
    device_manager_decoder_service_CreateVideoDecoder,
};

static HRESULT WINAPI device_manager_QueryInterface(IDirect3DDeviceManager9 *iface, REFIID riid, void **obj)
{
    TRACE("%p, %s, %p.\n", iface, debugstr_guid(riid), obj);

    if (IsEqualIID(&IID_IDirect3DDeviceManager9, riid) ||
            IsEqualIID(&IID_IUnknown, riid))
    {
        *obj = iface;
        IDirect3DDeviceManager9_AddRef(iface);
        return S_OK;
    }

    WARN("Unsupported interface %s.\n", debugstr_guid(riid));
    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI device_manager_AddRef(IDirect3DDeviceManager9 *iface)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    ULONG refcount = InterlockedIncrement(&manager->refcount);

    TRACE("%p, refcount %lu.\n", iface, refcount);

    return refcount;
}

static ULONG WINAPI device_manager_Release(IDirect3DDeviceManager9 *iface)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    ULONG refcount = InterlockedDecrement(&manager->refcount);
    size_t i;

    TRACE("%p, refcount %lu.\n", iface, refcount);

    if (!refcount)
    {
        if (manager->device)
            IDirect3DDevice9_Release(manager->device);
        DeleteCriticalSection(&manager->cs);
        for (i = 0; i < manager->count; ++i)
        {
            if (manager->handles[i].state_block)
                IDirect3DStateBlock9_Release(manager->handles[i].state_block);
        }
        free(manager->handles);
        free(manager);
    }

    return refcount;
}

typedef HRESULT (WINAPI *d3d9_present_fn)(IDirect3DDevice9 *device, const RECT *src, const RECT *dst,
        HWND window, const RGNDATA *dirty);
typedef HRESULT (WINAPI *d3d9_presentex_fn)(IDirect3DDevice9 *device, const RECT *src, const RECT *dst,
        HWND window, const RGNDATA *dirty, DWORD flags);
typedef HRESULT (WINAPI *d3d9_stretchrect_fn)(IDirect3DDevice9 *device, IDirect3DSurface9 *src,
        const RECT *src_rect, IDirect3DSurface9 *dst, const RECT *dst_rect, D3DTEXTUREFILTERTYPE filter);
typedef HRESULT (WINAPI *d3d9_colorfill_fn)(IDirect3DDevice9 *device, IDirect3DSurface9 *surface,
        const RECT *rect, D3DCOLOR color);
typedef HRESULT (WINAPI *d3d9_setrt_fn)(IDirect3DDevice9 *device, DWORD index, IDirect3DSurface9 *surface);
typedef HRESULT (WINAPI *d3d9_clear_fn)(IDirect3DDevice9 *device, DWORD rect_count, const D3DRECT *rects,
        DWORD flags, D3DCOLOR color, float z, DWORD stencil);
typedef HRESULT (WINAPI *d3d9_drawprim_fn)(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT start, UINT prim_count);
typedef HRESULT (WINAPI *d3d9_drawidx_fn)(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        INT base, UINT min_vertex, UINT num_vertices, UINT start, UINT prim_count);
typedef HRESULT (WINAPI *d3d9_drawprimup_fn)(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT prim_count, const void *data, UINT stride);
typedef HRESULT (WINAPI *d3d9_drawidxup_fn)(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT min_vertex, UINT num_vertices, UINT prim_count, const void *index_data,
        D3DFORMAT index_format, const void *data, UINT stride);

static d3d9_present_fn orig_d3d9_present;
static d3d9_presentex_fn orig_d3d9_presentex;
static d3d9_stretchrect_fn orig_d3d9_stretchrect;
static d3d9_colorfill_fn orig_d3d9_colorfill;
static d3d9_setrt_fn orig_d3d9_setrt;
static d3d9_clear_fn orig_d3d9_clear;
static d3d9_drawprim_fn orig_d3d9_drawprim;
static d3d9_drawidx_fn orig_d3d9_drawidx;
static d3d9_drawprimup_fn orig_d3d9_drawprimup;
static d3d9_drawidxup_fn orig_d3d9_drawidxup;
static LONG d3d9_stretch_count;
static LONG cnt_clear, cnt_colorfill, cnt_draw, cnt_drawidx, cnt_drawup, cnt_drawidxup, cnt_setrt;
static DWORD last_clear_flags, last_clear_color, last_fill_color;
static IDirect3DSurface9 *last_fill_surface;
static IDirect3DSurface9 *last_setrt;
static IDirect3DDevice9 *last_stretch_device[4];
static IDirect3DSurface9 *last_stretch_dst[4];
static IDirect3DDevice9 *present_devices[4];
static LONG present_counts[4];
static IDirect3DSurface9 *nv12_rgb_surface;
static IDirect3DDevice9 *nv12_rgb_device;
static UINT nv12_rgb_width;
static UINT nv12_rgb_height;

static LONG nv12_diag_waits;
static LONG nv12_have_content;
static LONG nv12_diag_frames;
static LONG frame_bmp_written;

static BYTE nv12_clamp(int value)
{
    if (value < 0)
        return 0;
    if (value > 255)
        return 255;
    return value;
}

static BOOL nv12_luma_has_contrast(const BYTE *samples, UINT count)
{
    unsigned long long acc = 0, acc2 = 0;
    UINT i;

    if (count < 8)
        return FALSE;

    for (i = 0; i < count; ++i)
    {
        acc += samples[i];
        acc2 += (unsigned long long)samples[i] * samples[i];
    }

    /* Variance above a flat field. A blank white or black frame is not worth freezing. */
    return acc2 * count - acc * acc > (unsigned long long)count * count * 16;
}

/* DXVK drops the staging buffer after Unlock of a non-render-target DEFAULT surface,
 * and a later READONLY LockRect allocates a fresh zeroed buffer instead of reading
 * the Vulkan image. GetRenderTargetData copies the image. Record both. */
static void dxva2_log_samples(const char *tag, HRESULT hr, IDirect3DSurface9 *surface,
        const D3DSURFACE_DESC *desc, const D3DLOCKED_RECT *locked)
{
    static const char *const name[] = { "tl", "mid", "br" };
    UINT x[3], y[3], i;

    if (!desc)
    {
        WARN("readback %s hr %#lx obj %p no-desc.\n", tag, hr, surface);
        return;
    }

    WARN("readback %s hr %#lx obj %p fmt %#x %ux%u pool %u usage %#x.\n",
            tag, hr, surface, desc->Format, desc->Width, desc->Height, desc->Pool, desc->Usage);

    if (FAILED(hr) || !locked || !locked->pBits || !locked->Pitch || desc->Width < 16 || desc->Height < 16)
        return;

    x[0] = 8;
    y[0] = 8;
    x[1] = desc->Width / 2;
    y[1] = desc->Height / 2;
    x[2] = desc->Width - 9;
    y[2] = desc->Height - 9;

    for (i = 0; i < 3; ++i)
    {
        const BYTE *p = (const BYTE *)locked->pBits + y[i] * locked->Pitch + x[i] * 4;

        WARN("readback %s %s xy %u,%u B %u G %u R %u.\n", tag, name[i], x[i], y[i], p[0], p[1], p[2]);
    }
}

static void dxva2_read_surface(IDirect3DDevice9 *device, IDirect3DSurface9 *surface,
        const char *lock_tag, const char *grtd_tag)
{
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT locked;
    IDirect3DSurface9 *sysmem = NULL;
    HRESULT hr;

    memset(&desc, 0, sizeof(desc));
    hr = IDirect3DSurface9_GetDesc(surface, &desc);
    if (FAILED(hr))
    {
        WARN("readback %s GetDesc hr %#lx obj %p.\n", grtd_tag, hr, surface);
        return;
    }

    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(device, desc.Width, desc.Height, desc.Format,
            D3DPOOL_SYSTEMMEM, &sysmem, NULL);
    if (FAILED(hr))
        WARN("readback %s sysmem hr %#lx obj %p fmt %#x %ux%u pool %u usage %#x.\n",
                grtd_tag, hr, surface, desc.Format, desc.Width, desc.Height, desc.Pool, desc.Usage);
    else
    {
        HRESULT copy_hr = IDirect3DDevice9_GetRenderTargetData(device, surface, sysmem);

        if (FAILED(copy_hr))
            WARN("readback %s GetRenderTargetData hr %#lx obj %p fmt %#x %ux%u pool %u usage %#x.\n",
                    grtd_tag, copy_hr, surface, desc.Format, desc.Width, desc.Height, desc.Pool, desc.Usage);
        else
        {
            memset(&locked, 0, sizeof(locked));
            copy_hr = IDirect3DSurface9_LockRect(sysmem, &locked, NULL, D3DLOCK_READONLY);
            if (FAILED(copy_hr))
                WARN("readback %s sysmem-lock hr %#lx obj %p fmt %#x %ux%u pool %u usage %#x.\n",
                        grtd_tag, copy_hr, surface, desc.Format, desc.Width, desc.Height, desc.Pool, desc.Usage);
            else
            {
                dxva2_log_samples(grtd_tag, S_OK, surface, &desc, &locked);
                IDirect3DSurface9_UnlockRect(sysmem);
            }
        }
        IDirect3DSurface9_Release(sysmem);
    }

    memset(&locked, 0, sizeof(locked));
    hr = IDirect3DSurface9_LockRect(surface, &locked, NULL, D3DLOCK_READONLY);
    if (SUCCEEDED(hr))
    {
        dxva2_log_samples(lock_tag, hr, surface, &desc, &locked);
        IDirect3DSurface9_UnlockRect(surface);
    }
    else
        dxva2_log_samples(lock_tag, hr, surface, &desc, NULL);
}

static void nv12_to_xrgb(const BYTE *nv12, UINT pitch, UINT width, UINT height, BYTE *dst, UINT dst_pitch)
{
    const BYTE *uv_plane = nv12 + pitch * height;
    UINT y, x;

    for (y = 0; y < height; ++y)
    {
        const BYTE *y_row = nv12 + y * pitch;
        const BYTE *uv_row = uv_plane + (y / 2) * pitch;
        BYTE *out = dst + y * dst_pitch;

        for (x = 0; x < width; ++x)
        {
            int c = y_row[x] - 16;
            int d = uv_row[x & ~1] - 128;
            int e = uv_row[(x & ~1) + 1] - 128;
            int yy = 298 * c;

            out[x * 4 + 0] = nv12_clamp((yy + 516 * d + 128) >> 8);
            out[x * 4 + 1] = nv12_clamp((yy - 100 * d - 208 * e + 128) >> 8);
            out[x * 4 + 2] = nv12_clamp((yy + 409 * e + 128) >> 8);
            out[x * 4 + 3] = 0;
        }
    }
}

static void write_frame_bmp(const BYTE *bgra, UINT src_pitch, UINT width, UINT height)
{
    static const char *const paths[] =
    {
        "Z:\\home\\deck\\Desktop\\yysls-frame.bmp",
        "Z:\\tmp\\yysls-frame.bmp",
    };
    HANDLE file = INVALID_HANDLE_VALUE;
    BYTE header[54];
    BYTE *row;
    DWORD size, written, bmp_height;
    UINT row_stride, y, x, i;
    const char *used = NULL;

    if (!bgra || !src_pitch || !width || !height || width > 4096 || height > 4096)
        return;

    row_stride = (width * 3u + 3u) & ~3u;
    row = malloc(row_stride);
    if (!row)
        return;

    for (i = 0; i < ARRAY_SIZE(paths); ++i)
    {
        file = CreateFileA(paths[i], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE)
        {
            used = paths[i];
            break;
        }
    }
    if (file == INVALID_HANDLE_VALUE)
    {
        WARN("frame bmp create failed, error %lu.\n", GetLastError());
        free(row);
        return;
    }

    size = 54 + row_stride * height;
    bmp_height = (DWORD)(-(int)height);
    memset(header, 0, sizeof(header));
    header[0] = 'B';
    header[1] = 'M';
    header[2] = (BYTE)size;
    header[3] = (BYTE)(size >> 8);
    header[4] = (BYTE)(size >> 16);
    header[5] = (BYTE)(size >> 24);
    header[10] = 54;
    header[14] = 40;
    header[18] = (BYTE)width;
    header[19] = (BYTE)(width >> 8);
    header[20] = (BYTE)(width >> 16);
    header[21] = (BYTE)(width >> 24);
    header[22] = (BYTE)bmp_height;
    header[23] = (BYTE)(bmp_height >> 8);
    header[24] = (BYTE)(bmp_height >> 16);
    header[25] = (BYTE)(bmp_height >> 24);
    header[26] = 1;
    header[28] = 24;
    WriteFile(file, header, sizeof(header), &written, NULL);

    for (y = 0; y < height; ++y)
    {
        const BYTE *src = bgra + (UINT_PTR)y * src_pitch;

        memset(row, 0, row_stride);
        for (x = 0; x < width; ++x)
        {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        WriteFile(file, row, row_stride, &written, NULL);
    }

    CloseHandle(file);
    free(row);
    WARN("frame bmp wrote %s %ux%u.\n", used, width, height);
}

static void show_publish(IDirect3DDevice9 *device, const BYTE *bgra, UINT pitch, UINT width, UINT height);
static void show_video_frame(IDirect3DDevice9 *device, IDirect3DSurface9 *rgb);

static HRESULT nv12_stretch_rgb(IDirect3DDevice9 *device, IDirect3DSurface9 *src, const RECT *src_rect,
        IDirect3DSurface9 *dst, const RECT *dst_rect, D3DTEXTUREFILTERTYPE filter)
{
    struct nv12_frame *slot = NULL;
    BYTE *copy = NULL;
    D3DLOCKED_RECT locked;
    UINT i, size, pitch, width, height;
    HRESULT hr;

    InitOnceExecuteOnce(&nv12_once, nv12_cs_init, NULL, NULL);
    EnterCriticalSection(&nv12_cs);
    for (i = 0; i < ARRAY_SIZE(nv12_frames); ++i)
    {
        if (nv12_frames[i].surface == src && nv12_frames[i].data)
        {
            slot = &nv12_frames[i];
            break;
        }
    }
    if (slot)
    {
        size = slot->pitch * slot->height + slot->pitch * (slot->height / 2);
        pitch = slot->pitch;
        width = slot->width;
        height = slot->height;
        if ((copy = malloc(size)))
            memcpy(copy, slot->data, size);
    }
    LeaveCriticalSection(&nv12_cs);

    if (!copy)
        return E_FAIL;

    if (!nv12_have_content && width >= 128 && height >= 2 && nv12_diag_waits < 90)
    {
        const BYTE *mid = copy + (height / 2) * pitch + width / 4;

        if (!nv12_luma_has_contrast(mid, 64))
        {
            if (++nv12_diag_waits == 1)
                WARN("readback wait: center luma is flat, waiting for a picture frame.\n");
            free(copy);
            return S_FALSE;
        }
        nv12_have_content = 1;
    }

    if (!nv12_rgb_surface || nv12_rgb_device != device || nv12_rgb_width != width || nv12_rgb_height != height)
    {
        if (nv12_rgb_surface)
            IDirect3DSurface9_Release(nv12_rgb_surface);
        nv12_rgb_surface = NULL;
        hr = IDirect3DDevice9_CreateOffscreenPlainSurface(device, width, height, D3DFMT_X8R8G8B8,
                D3DPOOL_DEFAULT, &nv12_rgb_surface, NULL);
        if (FAILED(hr))
        {
            free(copy);
            WARN("Failed to create RGB blit surface, hr %#lx.\n", hr);
            return hr;
        }
        nv12_rgb_device = device;
        nv12_rgb_width = width;
        nv12_rgb_height = height;
    }

    hr = IDirect3DSurface9_LockRect(nv12_rgb_surface, &locked, NULL, D3DLOCK_DISCARD);
    if (FAILED(hr))
    {
        free(copy);
        WARN("Failed to lock RGB blit surface, hr %#lx.\n", hr);
        return hr;
    }
    nv12_to_xrgb(copy, pitch, width, height, locked.pBits, locked.Pitch);
    free(copy);
    show_publish(device, locked.pBits, locked.Pitch, width, height);
    if (InterlockedCompareExchange(&frame_bmp_written, 1, 0) == 0)
        write_frame_bmp(locked.pBits, locked.Pitch, width, height);
    if (InterlockedIncrement(&nv12_diag_frames) == 1)
    {
        D3DSURFACE_DESC rgb_desc;

        memset(&rgb_desc, 0, sizeof(rgb_desc));
        IDirect3DSurface9_GetDesc(nv12_rgb_surface, &rgb_desc);
        dxva2_log_samples("cpu", S_OK, nv12_rgb_surface, &rgb_desc, &locked);
        IDirect3DSurface9_UnlockRect(nv12_rgb_surface);
        dxva2_read_surface(device, nv12_rgb_surface, "rgb-lock", "rgb-grtd");
    }
    else
        IDirect3DSurface9_UnlockRect(nv12_rgb_surface);

    hr = orig_d3d9_stretchrect(device, nv12_rgb_surface, src_rect, dst, dst_rect, filter);
    if (nv12_diag_frames == 1)
    {
        WARN("readback stretch hr %#lx src %p dst %p waits %ld.\n", hr, nv12_rgb_surface, dst, nv12_diag_waits);
        if (SUCCEEDED(hr) && dst)
            dxva2_read_surface(device, dst, "dst-lock", "dst-grtd");
    }
    if (FAILED(hr))
    {
        IDirect3DSurface9_Release(nv12_rgb_surface);
        nv12_rgb_surface = NULL;
        return hr;
    }
    return hr;
}

static BOOL same_surface(IDirect3DSurface9 *a, IDirect3DSurface9 *b)
{
    static const GUID iid_unknown = { 0, 0, 0, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 } };
    IUnknown *ua = NULL, *ub = NULL;
    BOOL same = FALSE;

    if (SUCCEEDED(IDirect3DSurface9_QueryInterface(a, &iid_unknown, (void **)&ua)) &&
            SUCCEEDED(IDirect3DSurface9_QueryInterface(b, &iid_unknown, (void **)&ub)))
        same = ua == ub;
    if (ua)
        IUnknown_Release(ua);
    if (ub)
        IUnknown_Release(ub);
    return same;
}

static void remember_stretch_dst(IDirect3DDevice9 *device, IDirect3DSurface9 *dst)
{
    int i, free_slot = -1;

    if (!device || !dst)
        return;

    InitOnceExecuteOnce(&nv12_once, nv12_cs_init, NULL, NULL);
    EnterCriticalSection(&nv12_cs);
    for (i = 0; i < 4; ++i)
    {
        if (last_stretch_device[i] == device)
        {
            if (last_stretch_dst[i] != dst)
            {
                if (last_stretch_dst[i])
                    IDirect3DSurface9_Release(last_stretch_dst[i]);
                last_stretch_dst[i] = dst;
                IDirect3DSurface9_AddRef(dst);
            }
            LeaveCriticalSection(&nv12_cs);
            return;
        }
        if (!last_stretch_device[i] && free_slot < 0)
            free_slot = i;
    }
    if (free_slot >= 0)
    {
        last_stretch_device[free_slot] = device;
        last_stretch_dst[free_slot] = dst;
        IDirect3DSurface9_AddRef(dst);
    }
    LeaveCriticalSection(&nv12_cs);
}

static IDirect3DSurface9 *copy_stretch_dst(IDirect3DDevice9 *device)
{
    IDirect3DSurface9 *dst = NULL;
    int i;

    InitOnceExecuteOnce(&nv12_once, nv12_cs_init, NULL, NULL);
    EnterCriticalSection(&nv12_cs);
    for (i = 0; i < 4; ++i)
    {
        if (last_stretch_device[i] == device && last_stretch_dst[i])
        {
            dst = last_stretch_dst[i];
            IDirect3DSurface9_AddRef(dst);
            break;
        }
    }
    LeaveCriticalSection(&nv12_cs);
    return dst;
}

typedef HWND (WINAPI *get_foreground_fn)(void);
typedef BOOL (WINAPI *get_rect_fn)(HWND hwnd, RECT *rect);
typedef HANDLE (WINAPI *get_prop_fn)(HWND hwnd, const WCHAR *name);
typedef HWND (WINAPI *get_hwnd_fn)(HWND hwnd);
typedef HWND (WINAPI *get_ancestor_fn)(HWND hwnd, UINT flags);
typedef HWND (WINAPI *get_window_fn)(HWND hwnd, UINT cmd);
typedef int (WINAPI *get_classname_fn)(HWND hwnd, char *name, int max);
typedef LONG_PTR (WINAPI *get_longptr_fn)(HWND hwnd, int index);
typedef LONG_PTR (WINAPI *set_longptr_fn)(HWND hwnd, int index, LONG_PTR value);
typedef HWND (WINAPI *set_parent_fn)(HWND child, HWND parent);
typedef BOOL (WINAPI *set_pos_fn)(HWND hwnd, HWND insert_after, int x, int y, int cx, int cy, UINT flags);
typedef BOOL (WINAPI *is_child_fn)(HWND parent, HWND child);
typedef DWORD (WINAPI *get_tid_fn)(HWND hwnd, DWORD *pid);
typedef int (WINAPI *get_text_fn)(HWND hwnd, char *text, int max);
typedef int (WINAPI *get_system_metrics_fn)(int index);
typedef ATOM (WINAPI *register_class_fn)(const WNDCLASSEXW *cls);
typedef HWND (WINAPI *create_window_fn)(DWORD ex, const WCHAR *class_name, const WCHAR *title, DWORD style,
        int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, void *param);
typedef BOOL (WINAPI *show_window_fn)(HWND hwnd, int cmd);
typedef BOOL (WINAPI *is_window_fn)(HWND hwnd);
typedef LRESULT (WINAPI *def_wndproc_fn)(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
typedef BOOL (WINAPI *peek_message_fn)(MSG *msg, HWND hwnd, UINT min, UINT max, UINT remove);
typedef BOOL (WINAPI *translate_message_fn)(const MSG *msg);
typedef LRESULT (WINAPI *dispatch_message_fn)(const MSG *msg);
typedef BOOL (WINAPI *destroy_window_fn)(HWND hwnd);

static get_foreground_fn p_GetForegroundWindow;
static get_rect_fn p_GetWindowRect;
static get_rect_fn p_GetClientRect;
static get_prop_fn p_GetPropW;
static get_hwnd_fn p_GetParent;
static get_ancestor_fn p_GetAncestor;
static get_window_fn p_GetWindow;
static get_classname_fn p_GetClassNameA;
static get_longptr_fn p_GetWindowLongPtrW;
static set_longptr_fn p_SetWindowLongPtrW;
static set_parent_fn p_SetParent;
static set_pos_fn p_SetWindowPos;
static is_child_fn p_IsChild;
static get_tid_fn p_GetWindowThreadProcessId;
static get_text_fn p_GetWindowTextA;
static get_system_metrics_fn p_GetSystemMetrics;
static register_class_fn p_RegisterClassExW;
static create_window_fn p_CreateWindowExW;
static show_window_fn p_ShowWindow;
static destroy_window_fn p_DestroyWindow;
static is_window_fn p_IsWindow;
static def_wndproc_fn p_DefWindowProcW;
static peek_message_fn p_PeekMessageW;
static translate_message_fn p_TranslateMessage;
static dispatch_message_fn p_DispatchMessageW;

static void load_user32_funcs(void)
{
    HMODULE user32;

    if (p_GetForegroundWindow || p_GetPropW)
        return;

    user32 = GetModuleHandleA("user32.dll");
    if (!user32)
        user32 = LoadLibraryA("user32.dll");
    if (!user32)
        return;

    p_GetForegroundWindow = (get_foreground_fn)GetProcAddress(user32, "GetForegroundWindow");
    p_GetWindowRect = (get_rect_fn)GetProcAddress(user32, "GetWindowRect");
    p_GetClientRect = (get_rect_fn)GetProcAddress(user32, "GetClientRect");
    p_GetPropW = (get_prop_fn)GetProcAddress(user32, "GetPropW");
    p_GetParent = (get_hwnd_fn)GetProcAddress(user32, "GetParent");
    p_GetAncestor = (get_ancestor_fn)GetProcAddress(user32, "GetAncestor");
    p_GetWindow = (get_window_fn)GetProcAddress(user32, "GetWindow");
    p_GetClassNameA = (get_classname_fn)GetProcAddress(user32, "GetClassNameA");
    p_GetWindowLongPtrW = (get_longptr_fn)GetProcAddress(user32, "GetWindowLongPtrW");
    p_SetWindowLongPtrW = (set_longptr_fn)GetProcAddress(user32, "SetWindowLongPtrW");
    p_SetParent = (set_parent_fn)GetProcAddress(user32, "SetParent");
    p_SetWindowPos = (set_pos_fn)GetProcAddress(user32, "SetWindowPos");
    p_IsChild = (is_child_fn)GetProcAddress(user32, "IsChild");
    p_GetWindowThreadProcessId = (get_tid_fn)GetProcAddress(user32, "GetWindowThreadProcessId");
    p_GetWindowTextA = (get_text_fn)GetProcAddress(user32, "GetWindowTextA");
    p_GetSystemMetrics = (get_system_metrics_fn)GetProcAddress(user32, "GetSystemMetrics");
    p_RegisterClassExW = (register_class_fn)GetProcAddress(user32, "RegisterClassExW");
    p_CreateWindowExW = (create_window_fn)GetProcAddress(user32, "CreateWindowExW");
    p_ShowWindow = (show_window_fn)GetProcAddress(user32, "ShowWindow");
    p_DestroyWindow = (destroy_window_fn)GetProcAddress(user32, "DestroyWindow");
    p_IsWindow = (is_window_fn)GetProcAddress(user32, "IsWindow");
    p_DefWindowProcW = (def_wndproc_fn)GetProcAddress(user32, "DefWindowProcW");
    p_PeekMessageW = (peek_message_fn)GetProcAddress(user32, "PeekMessageW");
    p_TranslateMessage = (translate_message_fn)GetProcAddress(user32, "TranslateMessage");
    p_DispatchMessageW = (dispatch_message_fn)GetProcAddress(user32, "DispatchMessageW");
}

static void log_hwnd(const char *tag, HWND hwnd)
{
    static const WCHAR whole_window_prop[] =
    {
        '_','_','w','i','n','e','_','x','1','1','_','w','h','o','l','e','_','w','i','n','d','o','w',0
    };
    RECT window_rect, client_rect;
    HANDLE xid = NULL;
    HWND parent = NULL, root = NULL, owner = NULL;
    char class_name[64];
    LONG_PTR style = 0, exstyle = 0;

    memset(&window_rect, 0, sizeof(window_rect));
    memset(&client_rect, 0, sizeof(client_rect));
    class_name[0] = 0;
    if (hwnd && p_GetWindowRect)
        p_GetWindowRect(hwnd, &window_rect);
    if (hwnd && p_GetClientRect)
        p_GetClientRect(hwnd, &client_rect);
    if (hwnd && p_GetPropW)
        xid = p_GetPropW(hwnd, whole_window_prop);
    if (hwnd && p_GetParent)
        parent = p_GetParent(hwnd);
    if (hwnd && p_GetAncestor)
        root = p_GetAncestor(hwnd, 2);
    if (hwnd && p_GetWindow)
        owner = p_GetWindow(hwnd, 4);
    if (hwnd && p_GetClassNameA)
        p_GetClassNameA(hwnd, class_name, sizeof(class_name));
    if (hwnd && p_GetWindowLongPtrW)
    {
        style = p_GetWindowLongPtrW(hwnd, -16);
        exstyle = p_GetWindowLongPtrW(hwnd, -20);
    }

    WARN("present-hwnd %s hwnd %p xid %p parent %p root %p owner %p style %#lx ex %#lx class %s window %ld,%ld-%ld,%ld client %ld,%ld-%ld,%ld.\n",
            tag, hwnd, xid, parent, root, owner, (unsigned long)style, (unsigned long)exstyle,
            class_name[0] ? class_name : "-",
            window_rect.left, window_rect.top, window_rect.right, window_rect.bottom,
            client_rect.left, client_rect.top, client_rect.right, client_rect.bottom);
}

static LONG next_present_count(IDirect3DDevice9 *device)
{
    int i;

    for (i = 0; i < 4; ++i)
    {
        if (present_devices[i] == device)
            return InterlockedIncrement(&present_counts[i]);
    }
    for (i = 0; i < 4; ++i)
    {
        if (!present_devices[i] &&
                InterlockedCompareExchangePointer((void **)&present_devices[i], device, NULL) == NULL)
            return InterlockedIncrement(&present_counts[i]);
    }
    for (i = 0; i < 4; ++i)
    {
        if (present_devices[i] == device)
            return InterlockedIncrement(&present_counts[i]);
    }
    return 0;
}

static void dxva2_log_present_target(IDirect3DDevice9 *device, LONG count, HWND override_window)
{
    D3DDEVICE_CREATION_PARAMETERS created;
    D3DPRESENT_PARAMETERS params;
    IDirect3DSurface9 *dest, *rt = NULL;
    IDirect3DSwapChain9 *chain;
    UINT chains, i;
    HRESULT hr;
    HWND foreground = NULL;

    load_user32_funcs();
    dest = copy_stretch_dst(device);

    memset(&created, 0, sizeof(created));
    hr = IDirect3DDevice9_GetCreationParameters(device, &created);
    WARN("present-create #%ld device %p hr %#lx focus %p flags %#lx.\n",
            count, device, hr, created.hFocusWindow, created.BehaviorFlags);
    log_hwnd("focus", created.hFocusWindow);
    if (p_GetForegroundWindow)
        foreground = p_GetForegroundWindow();
    log_hwnd("foreground", foreground);
    log_hwnd("override", override_window);
    if (p_IsChild)
        WARN("present-rel #%ld focus-child-of-foreground %d foreground-child-of-focus %d.\n",
                count, p_IsChild(foreground, created.hFocusWindow),
                p_IsChild(created.hFocusWindow, foreground));

    hr = IDirect3DDevice9_GetRenderTarget(device, 0, &rt);
    WARN("present-rt #%ld hr %#lx rt %p dest %p same-ptr %d.\n",
            count, hr, rt, dest, rt && dest && rt == dest);
    if (rt)
        IDirect3DSurface9_Release(rt);

    chains = IDirect3DDevice9_GetNumberOfSwapChains(device);
    WARN("present-chains #%ld device %p count %u clear %ld fill %ld draw %ld drawidx %ld drawup %ld drawidxup %ld setrt %ld last-clear %#lx/%#lx last-fill %#lx surface %p last-setrt %p.\n",
            count, device, chains, cnt_clear, cnt_colorfill, cnt_draw, cnt_drawidx, cnt_drawup,
            cnt_drawidxup, cnt_setrt, last_clear_flags, last_clear_color, last_fill_color,
            last_fill_surface, last_setrt);

    for (i = 0; i < chains && i < 3; ++i)
    {
        IDirect3DSurface9 *bb = NULL;
        int same_ptr, same_unk;

        chain = NULL;
        hr = IDirect3DDevice9_GetSwapChain(device, i, &chain);
        if (FAILED(hr) || !chain)
        {
            WARN("present-chain #%ld chain %u hr %#lx.\n", count, i, hr);
            continue;
        }

        memset(&params, 0, sizeof(params));
        hr = IDirect3DSwapChain9_GetPresentParameters(chain, &params);
        WARN("present-params #%ld chain %u hr %#lx hwnd %p windowed %d %ux%u fmt %#x swap %#x.\n",
                count, i, hr, params.hDeviceWindow, params.Windowed, params.BackBufferWidth,
                params.BackBufferHeight, (unsigned)params.BackBufferFormat, (unsigned)params.SwapEffect);
        log_hwnd("device-window", params.hDeviceWindow);

        hr = IDirect3DSwapChain9_GetBackBuffer(chain, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        same_ptr = bb && dest && bb == dest;
        same_unk = same_ptr || (bb && dest && same_surface(bb, dest));
        WARN("present-bb #%ld chain %u hr %#lx bb %p dest %p same-ptr %d same-unk %d.\n",
                count, i, hr, bb, dest, same_ptr, same_unk);
        if (SUCCEEDED(hr) && bb && (count == 1 || count == 30))
            dxva2_read_surface(device, bb, "bb-lock", "bb-grtd");
        if (bb)
            IDirect3DSurface9_Release(bb);
        IDirect3DSwapChain9_Release(chain);
    }

    if (dest)
        IDirect3DSurface9_Release(dest);
}

static HRESULT WINAPI hooked_d3d9_colorfill(IDirect3DDevice9 *device, IDirect3DSurface9 *surface,
        const RECT *rect, D3DCOLOR color)
{
    LONG n = InterlockedIncrement(&cnt_colorfill);

    last_fill_color = color;
    last_fill_surface = surface;
    if (n <= 4)
        WARN("draw-fill #%ld surface %p color %#lx.\n", n, surface, color);
    return orig_d3d9_colorfill(device, surface, rect, color);
}

static HRESULT WINAPI hooked_d3d9_setrt(IDirect3DDevice9 *device, DWORD index, IDirect3DSurface9 *surface)
{
    LONG n = InterlockedIncrement(&cnt_setrt);

    if (index == 0)
        last_setrt = surface;
    if (n <= 8)
        WARN("draw-setrt #%ld index %lu surface %p.\n", n, index, surface);
    return orig_d3d9_setrt(device, index, surface);
}

static HRESULT WINAPI hooked_d3d9_clear(IDirect3DDevice9 *device, DWORD rect_count, const D3DRECT *rects,
        DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    LONG n = InterlockedIncrement(&cnt_clear);

    last_clear_flags = flags;
    last_clear_color = color;
    if (n <= 4)
        WARN("draw-clear #%ld flags %#lx color %#lx rects %lu.\n", n, flags, color, rect_count);
    return orig_d3d9_clear(device, rect_count, rects, flags, color, z, stencil);
}

static HRESULT WINAPI hooked_d3d9_drawprim(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT start, UINT prim_count)
{
    LONG n = InterlockedIncrement(&cnt_draw);

    if (n <= 2)
        WARN("draw-prim #%ld type %u start %u count %u.\n", n, type, start, prim_count);
    return orig_d3d9_drawprim(device, type, start, prim_count);
}

static HRESULT WINAPI hooked_d3d9_drawidx(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        INT base, UINT min_vertex, UINT num_vertices, UINT start, UINT prim_count)
{
    LONG n = InterlockedIncrement(&cnt_drawidx);

    if (n <= 2)
        WARN("draw-idx #%ld type %u count %u.\n", n, type, prim_count);
    return orig_d3d9_drawidx(device, type, base, min_vertex, num_vertices, start, prim_count);
}

static HRESULT WINAPI hooked_d3d9_drawprimup(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT prim_count, const void *data, UINT stride)
{
    LONG n = InterlockedIncrement(&cnt_drawup);

    if (n <= 2)
        WARN("draw-primup #%ld type %u count %u.\n", n, type, prim_count);
    return orig_d3d9_drawprimup(device, type, prim_count, data, stride);
}

static HRESULT WINAPI hooked_d3d9_drawidxup(IDirect3DDevice9 *device, D3DPRIMITIVETYPE type,
        UINT min_vertex, UINT num_vertices, UINT prim_count, const void *index_data,
        D3DFORMAT index_format, const void *data, UINT stride)
{
    LONG n = InterlockedIncrement(&cnt_drawidxup);

    if (n <= 2)
        WARN("draw-idxup #%ld type %u count %u.\n", n, type, prim_count);
    return orig_d3d9_drawidxup(device, type, min_vertex, num_vertices, prim_count, index_data,
            index_format, data, stride);
}

#define DXVA2_WS_POPUP         0x80000000u
#define DXVA2_WS_CHILD         0x40000000u
#define DXVA2_WS_VISIBLE       0x10000000u
#define DXVA2_WS_CAPTION       0x00c00000u
#define DXVA2_WS_THICKFRAME    0x00040000u
#define DXVA2_WS_SYSMENU       0x00080000u
#define DXVA2_SWP_NOSIZE       0x0001u
#define DXVA2_SWP_NOMOVE       0x0002u
#define DXVA2_SWP_NOACTIVATE   0x0010u
#define DXVA2_SWP_FRAMECHANGED 0x0020u
#define DXVA2_SWP_SHOWWINDOW   0x0040u

static const WCHAR whole_window_prop[] =
{
    '_','_','w','i','n','e','_','x','1','1','_','w','h','o','l','e','_','w','i','n','d','o','w',0
};

struct present_dev
{
    IDirect3DDevice9 *device;
    HWND video;
    HWND host;
    HWND override;
    int decided;
    int child_ok;
    int width;
    int height;
};

struct child_job
{
    HWND video;
    HWND host;
    int busy;
    int done;
    int ok;
    int width;
    int height;
};

static struct present_dev present_state[4];
static struct child_job child_jobs[4];
static CRITICAL_SECTION present_cs;
static INIT_ONCE present_once = INIT_ONCE_STATIC_INIT;
static LONG host_wait_logged;

static BOOL CALLBACK present_cs_init(INIT_ONCE *once, void *param, void **context)
{
    InitializeCriticalSection(&present_cs);
    return TRUE;
}

static void present_lock(void)
{
    InitOnceExecuteOnce(&present_once, present_cs_init, NULL, NULL);
    EnterCriticalSection(&present_cs);
}

static char present_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c + 32;
    return c;
}

static int present_contains(const char *text, const char *needle)
{
    int i, j;

    if (!text || !needle || !needle[0])
        return 0;
    for (i = 0; text[i]; ++i)
    {
        for (j = 0; needle[j]; ++j)
        {
            if (!text[i + j] || present_lower(text[i + j]) != present_lower(needle[j]))
                break;
        }
        if (!needle[j])
            return 1;
    }
    return 0;
}

static int present_starts(const char *text, const char *prefix)
{
    if (!text || !prefix)
        return 0;
    while (*prefix)
    {
        if (*text++ != *prefix++)
            return 0;
    }
    return 1;
}

static HANDLE present_xid(HWND hwnd)
{
    if (!hwnd || !p_GetPropW)
        return NULL;
    return p_GetPropW(hwnd, whole_window_prop);
}

static int present_same_process(HWND left, HWND right)
{
    DWORD left_pid = 0, right_pid = 0;

    if (!p_GetWindowThreadProcessId)
        return 1;
    p_GetWindowThreadProcessId(left, &left_pid);
    p_GetWindowThreadProcessId(right, &right_pid);
    return left_pid && left_pid == right_pid;
}

static int present_host_ok(HWND video, HWND host)
{
    char class_name[96];
    RECT rect;

    if (!host || host == video || !present_xid(host))
        return 0;
    if (p_IsChild && p_IsChild(video, host))
        return 0;
    if (!present_same_process(video, host))
        return 0;

    class_name[0] = 0;
    if (p_GetClassNameA)
        p_GetClassNameA(host, class_name, sizeof(class_name));
    if (present_contains(class_name, "overlay"))
        return 0;

    if (!p_GetWindowRect)
        return 1;
    memset(&rect, 0, sizeof(rect));
    p_GetWindowRect(host, &rect);
    return (rect.right - rect.left) >= 32 && (rect.bottom - rect.top) >= 32;
}

static int present_host_score(HWND host, HWND foreground)
{
    char class_name[96];

    class_name[0] = 0;
    if (p_GetClassNameA)
        p_GetClassNameA(host, class_name, sizeof(class_name));
    if (present_starts(class_name, "steam_app_"))
        return 3;
    if (present_contains(class_name, "qt"))
        return 2;
    if (host == foreground)
        return 1;
    return 0;
}

static HWND present_identify_host(HWND video)
{
    HWND candidates[4];
    HWND foreground = NULL;
    HWND best = NULL;
    char class_name[96];
    int count = 0, i, best_score = 0, score;

    if (p_GetForegroundWindow)
        foreground = p_GetForegroundWindow();
    if (p_GetAncestor)
        candidates[count++] = p_GetAncestor(video, 2);
    if (p_GetParent)
        candidates[count++] = p_GetParent(video);
    if (p_GetWindow)
        candidates[count++] = p_GetWindow(video, 4);
    candidates[count++] = foreground;

    for (i = 0; i < count; ++i)
    {
        if (!present_host_ok(video, candidates[i]))
            continue;
        score = present_host_score(candidates[i], foreground);
        if (score > best_score)
        {
            best = candidates[i];
            best_score = score;
        }
    }

    class_name[0] = 0;
    if (best && p_GetClassNameA)
        p_GetClassNameA(best, class_name, sizeof(class_name));
    if (best)
        WARN("present-child host %p score %d class %s.\n", best, best_score, class_name[0] ? class_name : "-");
    return best;
}

static void present_place(HWND video, HWND host, int *width, int *height)
{
    RECT rect;
    int w, h;

    if (!p_SetWindowPos)
        return;
    memset(&rect, 0, sizeof(rect));
    if (p_GetClientRect)
        p_GetClientRect(host, &rect);
    w = rect.right - rect.left;
    h = rect.bottom - rect.top;
    if ((w < 32 || h < 32) && p_GetWindowRect)
    {
        p_GetWindowRect(host, &rect);
        w = rect.right - rect.left;
        h = rect.bottom - rect.top;
    }
    if (w < 32 || h < 32)
        return;
    p_SetWindowPos(video, NULL, 0, 0, w, h,
            DXVA2_SWP_NOACTIVATE | DXVA2_SWP_FRAMECHANGED | DXVA2_SWP_SHOWWINDOW);
    if (width)
        *width = w;
    if (height)
        *height = h;
}

static int present_attach(HWND video, HWND host, int *width, int *height)
{
    LONG_PTR style, new_style;
    HWND parent = NULL, root = NULL, previous;
    HANDLE xid;
    DWORD video_tid = 0, host_tid = 0, video_pid = 0, host_pid = 0;
    char title[80];

    title[0] = 0;
    if (p_GetWindowTextA)
        p_GetWindowTextA(host, title, sizeof(title));
    if (p_GetWindowThreadProcessId)
    {
        video_tid = p_GetWindowThreadProcessId(video, &video_pid);
        host_tid = p_GetWindowThreadProcessId(host, &host_pid);
    }
    WARN("present-child threads video %p tid %lu pid %lu host %p tid %lu pid %lu current %lu title %s.\n",
            video, video_tid, video_pid, host, host_tid, host_pid, GetCurrentThreadId(),
            title[0] ? title : "-");
    log_hwnd("video-before", video);
    log_hwnd("host-before", host);
    if (p_IsChild)
        WARN("present-child before is-child %d.\n", p_IsChild(host, video));

    if (p_GetWindowLongPtrW && p_SetWindowLongPtrW)
    {
        style = p_GetWindowLongPtrW(video, -16);
        new_style = style & ~(LONG_PTR)(DXVA2_WS_POPUP | DXVA2_WS_CAPTION | DXVA2_WS_THICKFRAME | DXVA2_WS_SYSMENU);
        new_style |= (LONG_PTR)(DXVA2_WS_CHILD | DXVA2_WS_VISIBLE);
        p_SetWindowLongPtrW(video, -16, new_style);
        WARN("present-child style %#lx -> %#lx.\n", (unsigned long)style, (unsigned long)new_style);
    }

    if (!p_SetParent)
    {
        WARN("present-child SetParent missing.\n");
        return 0;
    }

    previous = p_SetParent(video, host);
    WARN("present-child SetParent previous %p error %lu.\n", previous, GetLastError());
    present_place(video, host, width, height);

    xid = present_xid(video);
    if (p_GetParent)
        parent = p_GetParent(video);
    if (p_GetAncestor)
        root = p_GetAncestor(video, 2);
    log_hwnd("video-after", video);
    if (p_IsChild)
        WARN("present-child after is-child %d.\n", p_IsChild(host, video));
    WARN("present-child result xid %p parent %p root %p.\n", xid, parent, root);

    if (!xid)
        return 0;
    if (p_IsChild)
        return p_IsChild(host, video);
    return parent == host || root == host;
}

static struct present_dev *present_slot_locked(IDirect3DDevice9 *device)
{
    int i, free_slot = -1;

    for (i = 0; i < 4; ++i)
    {
        if (present_state[i].device == device)
            return &present_state[i];
        if (!present_state[i].device && free_slot < 0)
            free_slot = i;
    }
    if (free_slot < 0)
        return NULL;
    memset(&present_state[free_slot], 0, sizeof(present_state[free_slot]));
    present_state[free_slot].device = device;
    return &present_state[free_slot];
}

static struct child_job *present_job_locked(HWND video, int create)
{
    int i, free_slot = -1;

    for (i = 0; i < 4; ++i)
    {
        if (child_jobs[i].video == video)
            return &child_jobs[i];
        if (!child_jobs[i].video && free_slot < 0)
            free_slot = i;
    }
    if (!create || free_slot < 0)
        return NULL;
    memset(&child_jobs[free_slot], 0, sizeof(child_jobs[free_slot]));
    child_jobs[free_slot].video = video;
    return &child_jobs[free_slot];
}

static void present_sync_size(struct present_dev *state)
{
    RECT rect;
    int w, h;

    if (!state || !state->child_ok || !state->video || !state->host || !p_GetClientRect || !p_SetWindowPos)
        return;

    memset(&rect, 0, sizeof(rect));
    p_GetClientRect(state->host, &rect);
    w = rect.right - rect.left;
    h = rect.bottom - rect.top;
    if (w < 32 || h < 32 || (w == state->width && h == state->height))
        return;

    WARN("present-child resize %dx%d -> %dx%d video %p host %p.\n",
            state->width, state->height, w, h, state->video, state->host);
    state->width = w;
    state->height = h;
    p_SetWindowPos(state->video, NULL, 0, 0, w, h,
            DXVA2_SWP_NOACTIVATE | DXVA2_SWP_FRAMECHANGED | DXVA2_SWP_SHOWWINDOW);
}

static HWND present_store(IDirect3DDevice9 *device, HWND video, HWND host, int child_ok, int width, int height)
{
    struct present_dev *state;
    HWND override;

    present_lock();
    state = present_slot_locked(device);
    if (state && state->decided && state->video == video)
    {
        override = state->override;
        LeaveCriticalSection(&present_cs);
        if (state->child_ok)
            present_sync_size(state);
        return override;
    }

    override = child_ok ? NULL : host;
    if (state)
    {
        state->video = video;
        state->host = host;
        state->child_ok = child_ok;
        state->width = width;
        state->height = height;
        state->override = override;
        state->decided = 1;
    }
    LeaveCriticalSection(&present_cs);

    WARN("present-child device %p video %p host %p attached %d present %p.\n",
            device, video, host, child_ok, override);
    if (state && state->child_ok)
        present_sync_size(state);
    return override;
}

static HWND select_present_target(IDirect3DDevice9 *device, HWND caller_window)
{
    D3DDEVICE_CREATION_PARAMETERS created;
    struct present_dev *state;
    struct child_job *job;
    HWND video, host, override = NULL;
    int child_ok = 0, width = 0, height = 0;

    if (caller_window)
        return caller_window;

    load_user32_funcs();
    if (!p_GetPropW)
        return NULL;

    memset(&created, 0, sizeof(created));
    if (FAILED(IDirect3DDevice9_GetCreationParameters(device, &created)) || !created.hFocusWindow)
        return NULL;
    video = created.hFocusWindow;

    present_lock();
    state = present_slot_locked(device);
    if (state && state->decided && state->video == video)
    {
        override = state->override;
        LeaveCriticalSection(&present_cs);
        if (state->child_ok)
            present_sync_size(state);
        return override;
    }
    job = present_job_locked(video, 0);
    if (job && job->busy)
    {
        LeaveCriticalSection(&present_cs);
        return NULL;
    }
    if (job && job->done)
    {
        child_ok = job->ok;
        host = job->host;
        width = job->width;
        height = job->height;
        LeaveCriticalSection(&present_cs);
        return present_store(device, video, host, child_ok, width, height);
    }
    LeaveCriticalSection(&present_cs);

    if (present_xid(video))
    {
        WARN("present-child device %p video %p already has xid %p.\n", device, video, present_xid(video));
        return present_store(device, video, NULL, 0, 0, 0);
    }

    host = present_identify_host(video);
    if (!host)
    {
        if (InterlockedIncrement(&host_wait_logged) == 1)
            WARN("present-child waiting, video %p has no xid and no host.\n", video);
        return NULL;
    }

    present_lock();
    state = present_slot_locked(device);
    if (state && state->decided && state->video == video)
    {
        override = state->override;
        LeaveCriticalSection(&present_cs);
        if (state->child_ok)
            present_sync_size(state);
        return override;
    }
    job = present_job_locked(video, 0);
    if (job && job->busy)
    {
        LeaveCriticalSection(&present_cs);
        return NULL;
    }
    if (job && job->done)
    {
        child_ok = job->ok;
        host = job->host;
        width = job->width;
        height = job->height;
        LeaveCriticalSection(&present_cs);
        return present_store(device, video, host, child_ok, width, height);
    }
    job = present_job_locked(video, 1);
    if (!job)
    {
        LeaveCriticalSection(&present_cs);
        return NULL;
    }
    job->host = host;
    job->busy = 1;
    LeaveCriticalSection(&present_cs);

    child_ok = present_attach(video, host, &width, &height);

    present_lock();
    job->ok = child_ok;
    job->width = width;
    job->height = height;
    job->done = 1;
    job->busy = 0;
    LeaveCriticalSection(&present_cs);

    return present_store(device, video, host, child_ok, width, height);
}

static LONG in_show;
static HWND show_latched;
static LONG show_moved;

static int show_visible_large(HWND hwnd)
{
    RECT rect;
    LONG_PTR style;
    int width, height;

    if (!hwnd || !present_xid(hwnd) || !p_GetWindowLongPtrW || !p_GetClientRect)
        return 0;
    style = p_GetWindowLongPtrW(hwnd, -16);
    if (!(style & 0x10000000))
        return 0;
    memset(&rect, 0, sizeof(rect));
    p_GetClientRect(hwnd, &rect);
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;
    return width >= 640 && height >= 360;
}

static LRESULT CALLBACK show_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (p_DefWindowProcW)
        return p_DefWindowProcW(hwnd, msg, wparam, lparam);
    return 0;
}

static void show_pump(void)
{
    MSG msg;
    int i;

    if (!p_PeekMessageW || !p_DispatchMessageW)
        return;
    for (i = 0; i < 32; ++i)
    {
        if (!p_PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
            break;
        if (p_TranslateMessage)
            p_TranslateMessage(&msg);
        p_DispatchMessageW(&msg);
    }
}

static HWND show_popup;
static LONG show_popup_guard;

/* The Qt top-level owns the video child. Wine then treats its swapchain as
   offscreen and reparents that X window under a 1x1 dummy, so the visible
   window stays black. A childless top-level keeps the swapchain attached. */
static HWND show_ensure_popup(void)
{
    static const WCHAR class_name[] = {'d','x','v','a','2','s','h','o','w',0};
    static const WCHAR title[] = {'y','y','s','l','s',0};
    WNDCLASSEXW cls;
    HWND created;
    int width = 1280, height = 800;

    load_user32_funcs();
    if (show_popup && p_IsWindow && !p_IsWindow(show_popup))
    {
        show_popup = NULL;
        InterlockedExchange(&show_popup_guard, 0);
    }
    if (show_popup && (!p_IsWindow || p_IsWindow(show_popup)))
        return show_popup;
    if (InterlockedCompareExchange(&show_popup_guard, 1, 0) != 0)
        return show_popup;
    if (!p_RegisterClassExW || !p_CreateWindowExW || !p_DefWindowProcW)
    {
        WARN("show-own popup user32 missing.\n");
        InterlockedExchange(&show_popup_guard, 0);
        return NULL;
    }

    memset(&cls, 0, sizeof(cls));
    cls.cbSize = sizeof(cls);
    cls.lpfnWndProc = show_wndproc;
    cls.hInstance = GetModuleHandleA("dxva2.dll");
    cls.lpszClassName = class_name;
    if (!p_RegisterClassExW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        WARN("show-own RegisterClass error %lu.\n", GetLastError());

    if (p_GetSystemMetrics)
    {
        width = p_GetSystemMetrics(SM_CXSCREEN);
        height = p_GetSystemMetrics(SM_CYSCREEN);
    }
    if (width < 640)
        width = 1280;
    if (height < 360)
        height = 800;

    created = p_CreateWindowExW(WS_EX_NOACTIVATE, class_name, title,
            WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, width, height, NULL, NULL, cls.hInstance, NULL);
    if (!created)
    {
        WARN("show-own CreateWindow error %lu.\n", GetLastError());
        InterlockedExchange(&show_popup_guard, 0);
        return NULL;
    }
    show_pump();
    show_popup = created;
    WARN("show-own popup %p xid %p %dx%d.\n", created, present_xid(created), width, height);
    return created;
}

static HWND show_pick_window(IDirect3DDevice9 *device)
{
    D3DDEVICE_CREATION_PARAMETERS created;
    HWND video, parent = NULL, root = NULL, foreground = NULL, popup;
    RECT rect;
    int width = 1280, height = 800;
    static LONG logged;

    load_user32_funcs();
    memset(&created, 0, sizeof(created));
    if (FAILED(IDirect3DDevice9_GetCreationParameters(device, &created)))
        video = NULL;
    else
        video = created.hFocusWindow;
    if (p_GetParent && video)
        parent = p_GetParent(video);
    if (p_GetAncestor && video)
        root = p_GetAncestor(video, 2);
    if (p_GetForegroundWindow)
        foreground = p_GetForegroundWindow();

    popup = show_ensure_popup();
    if (popup)
        show_latched = popup;
    else if (!show_visible_large(show_latched))
    {
        if (show_visible_large(foreground))
            show_latched = foreground;
        else if (show_visible_large(root) && root != video)
            show_latched = root;
        else if (show_visible_large(parent) && parent != video)
            show_latched = parent;
        else if (show_visible_large(video))
            show_latched = video;
    }

    if (show_latched && p_SetWindowPos && p_GetWindowRect &&
            InterlockedCompareExchange(&show_moved, 1, 0) == 0)
    {
        HWND measure = (root && root != video) ? root : show_latched;

        memset(&rect, 0, sizeof(rect));
        p_GetWindowRect(measure, &rect);
        if (rect.right - rect.left >= 640 && rect.bottom - rect.top >= 360)
        {
            width = rect.right - rect.left;
            height = rect.bottom - rect.top;
        }
        p_SetWindowPos(show_latched, (HWND)(LONG_PTR)-1, 0, 0, width, height,
                DXVA2_SWP_NOACTIVATE | DXVA2_SWP_SHOWWINDOW);
        WARN("show-own place %p to %dx%d.\n", show_latched, width, height);
    }

    if (InterlockedIncrement(&logged) == 1)
    {
        log_hwnd("show-video", video);
        log_hwnd("show-parent", parent);
        log_hwnd("show-root", root);
        log_hwnd("show-foreground", foreground);
        WARN("show-own latch %p video-xid %p parent-xid %p root-xid %p foreground-xid %p.\n",
                show_latched, present_xid(video), present_xid(parent), present_xid(root),
                present_xid(foreground));
    }
    return show_latched;
}

typedef IDirect3D9 *(WINAPI *d3dcreate9_fn)(UINT);

static IDirect3D9 *own_d3d;
static IDirect3DDevice9 *own_device;
static IDirect3DSurface9 *own_stage;
static HWND own_hwnd;
static UINT own_win_w, own_win_h, own_src_w, own_src_h;
static LONG show_live;
static LONG own_fail_logged;

static void own_release(void)
{
    if (own_stage)
        IDirect3DSurface9_Release(own_stage);
    if (own_device)
        IDirect3DDevice9_Release(own_device);
    if (own_d3d)
        IDirect3D9_Release(own_d3d);
    own_stage = NULL;
    own_device = NULL;
    own_d3d = NULL;
    own_hwnd = NULL;
    own_win_w = own_win_h = own_src_w = own_src_h = 0;
}

static int own_ensure(HWND window, UINT src_w, UINT src_h)
{
    RECT rect;
    UINT width, height;
    D3DPRESENT_PARAMETERS present;
    HRESULT hr;
    HMODULE module;
    d3dcreate9_fn create9;

    if (!window || !p_GetClientRect || src_w < 16 || src_h < 16 || src_w > 4096 || src_h > 4096)
        return 0;
    memset(&rect, 0, sizeof(rect));
    p_GetClientRect(window, &rect);
    width = rect.right > rect.left ? rect.right - rect.left : 0;
    height = rect.bottom > rect.top ? rect.bottom - rect.top : 0;
    if (width < 32 || height < 32)
        return 0;

    if (own_device && own_hwnd == window && own_win_w == width && own_win_h == height)
    {
        if (own_stage && own_src_w == src_w && own_src_h == src_h)
            return 1;
        if (own_stage)
            IDirect3DSurface9_Release(own_stage);
        own_stage = NULL;
        hr = IDirect3DDevice9_CreateOffscreenPlainSurface(own_device, src_w, src_h, D3DFMT_X8R8G8B8,
                D3DPOOL_DEFAULT, &own_stage, NULL);
        if (FAILED(hr))
            return 0;
        own_src_w = src_w;
        own_src_h = src_h;
        return 1;
    }

    own_release();
    module = GetModuleHandleA("d3d9.dll");
    if (!module)
        module = LoadLibraryA("d3d9.dll");
    create9 = module ? (d3dcreate9_fn)GetProcAddress(module, "Direct3DCreate9") : NULL;
    own_d3d = create9 ? create9(D3D_SDK_VERSION) : NULL;
    if (!own_d3d)
        return 0;

    memset(&present, 0, sizeof(present));
    present.BackBufferWidth = width;
    present.BackBufferHeight = height;
    present.BackBufferFormat = D3DFMT_X8R8G8B8;
    present.BackBufferCount = 1;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.hDeviceWindow = window;
    present.Windowed = TRUE;
    present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    hr = IDirect3D9_CreateDevice(own_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
            D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &present, &own_device);
    if (FAILED(hr) || !own_device)
    {
        if (InterlockedIncrement(&own_fail_logged) == 1)
            WARN("show-own CreateDevice hr %#lx window %p %ux%u.\n", hr, window, width, height);
        own_release();
        return 0;
    }
    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(own_device, src_w, src_h, D3DFMT_X8R8G8B8,
            D3DPOOL_DEFAULT, &own_stage, NULL);
    if (FAILED(hr) || !own_stage)
    {
        if (InterlockedIncrement(&own_fail_logged) == 1)
            WARN("show-own stage hr %#lx %ux%u.\n", hr, src_w, src_h);
        own_release();
        return 0;
    }
    own_hwnd = window;
    own_win_w = width;
    own_win_h = height;
    own_src_w = src_w;
    own_src_h = src_h;
    WARN("show-own device %p window %p swap %ux%u frame %ux%u.\n", own_device, window, width, height, src_w, src_h);
    return 1;
}

static HWND show_cover;
static IDirect3DDevice9 *show_sdk_device;
static CRITICAL_SECTION show_publish_cs;
static INIT_ONCE show_publish_once = INIT_ONCE_STATIC_INIT;
static HANDLE show_event;
static BYTE *show_bgra;
static UINT show_bgra_pitch, show_bgra_w, show_bgra_h;
static UINT show_active_w, show_active_h;
static LONG show_thread_started;
static DWORD show_frame_tick;

static BOOL CALLBACK show_publish_init(INIT_ONCE *once, void *param, void **context)
{
    (void)once;
    (void)param;
    (void)context;
    InitializeCriticalSection(&show_publish_cs);
    show_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    return TRUE;
}

static void show_note_cover(IDirect3DDevice9 *device)
{
    D3DDEVICE_CREATION_PARAMETERS created;
    HWND video, root;

    if (show_cover || !device)
        return;
    load_user32_funcs();
    memset(&created, 0, sizeof(created));
    if (FAILED(IDirect3DDevice9_GetCreationParameters(device, &created)))
        return;
    video = created.hFocusWindow;
    root = (p_GetAncestor && video) ? p_GetAncestor(video, 2) : NULL;
    if (!root && p_GetParent)
        root = p_GetParent(video);
    if (!root)
        root = video;
    show_cover = root;
}

static void show_pin(HWND window)
{
    struct pin_window_params params;
    static LONG ticks;
    static LONG fail_logged;

    if (!window)
        return;
    /* Prefer infrequent correction. pin_window already no-ops when the
       window is override-redirect at the origin; raising every few frames
       only fights the Qt cover when it climbs above us. */
    if ((InterlockedIncrement(&ticks) % 90) != 1)
        return;
    params.window = (UINT64)(ULONG_PTR)present_xid(window);
    params.cover = (show_cover && show_cover != window) ? (UINT64)(ULONG_PTR)present_xid(show_cover) : 0;
    if (!params.window)
        return;
    if (FAILED(DXVA2_CALL(pin_window, &params)) && InterlockedIncrement(&fail_logged) == 1)
        WARN("show-own pin failed xid %p cover %p.\n",
                (void *)(ULONG_PTR)params.window, (void *)(ULONG_PTR)params.cover);
}

static void show_present_bgra(const BYTE *bgra, UINT pitch, UINT width, UINT height,
        UINT active_w, UINT active_h)
{
    D3DLOCKED_RECT dst_lock;
    IDirect3DSurface9 *backbuffer = NULL;
    HWND window;
    HRESULT hr;
    UINT y, row_bytes;
    LONG count;
    static LONG show_count;
    static LONG same_device_logged;

    if (!bgra || !orig_d3d9_present || !orig_d3d9_stretchrect)
        return;
    window = show_ensure_popup();
    if (!window || !own_ensure(window, width, height))
        return;
    if (own_device == show_sdk_device)
    {
        if (InterlockedIncrement(&same_device_logged) == 1)
            WARN("show-own device aliased the game device %p.\n", own_device);
        own_release();
        return;
    }

    memset(&dst_lock, 0, sizeof(dst_lock));
    hr = IDirect3DSurface9_LockRect(own_stage, &dst_lock, NULL, D3DLOCK_DISCARD);
    if (FAILED(hr) || dst_lock.Pitch <= 0)
    {
        WARN("show-own lock stage %#lx.\n", hr);
        own_release();
        return;
    }
    row_bytes = width * 4;
    if (row_bytes > pitch)
        row_bytes = pitch;
    if (row_bytes > (UINT)dst_lock.Pitch)
        row_bytes = dst_lock.Pitch;
    for (y = 0; y < height; ++y)
        memcpy((BYTE *)dst_lock.pBits + (UINT_PTR)y * dst_lock.Pitch,
                bgra + (UINT_PTR)y * pitch, row_bytes);
    IDirect3DSurface9_UnlockRect(own_stage);

    hr = IDirect3DDevice9_GetBackBuffer(own_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backbuffer);
    if (SUCCEEDED(hr) && backbuffer)
    {
        RECT src_rect;
        UINT crop_w = active_w ? active_w : width;
        UINT crop_h = active_h ? active_h : height;
        const RECT *src = NULL;

        if (crop_w > width)
            crop_w = width;
        if (crop_h > height)
            crop_h = height;
        if (crop_w >= 16 && crop_h >= 16 && (crop_w < width || crop_h < height))
        {
            src_rect.left = 0;
            src_rect.top = 0;
            src_rect.right = (LONG)crop_w;
            src_rect.bottom = (LONG)crop_h;
            src = &src_rect;
        }
        hr = orig_d3d9_stretchrect(own_device, own_stage, src, backbuffer, NULL, D3DTEXF_LINEAR);
    }
    if (backbuffer)
        IDirect3DSurface9_Release(backbuffer);
    if (SUCCEEDED(hr))
        hr = orig_d3d9_present(own_device, NULL, NULL, NULL, NULL);
    if (FAILED(hr))
    {
        static LONG present_fail_logged;

        if (InterlockedIncrement(&present_fail_logged) <= 4)
            WARN("show-own present hr %#lx.\n", hr);
        own_release();
        return;
    }
    show_live = 1;
    show_pin(window);

    count = InterlockedIncrement(&show_count);
    if (count <= 2 || count == 30 || (count % 300) == 0)
        WARN("show-own-embed #%ld hr %#lx window %p crop %ux%u of %ux%u.\n",
                count, hr, window, active_w ? active_w : width, active_h ? active_h : height,
                width, height);
}

/* The show thread repeats the last frame, so a short gap is a hitch, not a quit.
   Only drop the popup after the stream has been gone long enough to be a disconnect. */
#define SHOW_STOP_MS 12000
static void show_close_popup(void)
{
    HWND window;
    static LONG closed_logged;

    if (in_show || !show_popup)
        return;
    EnterCriticalSection(&show_publish_cs);
    if (!show_frame_tick || (DWORD)(GetTickCount() - show_frame_tick) < SHOW_STOP_MS)
    {
        LeaveCriticalSection(&show_publish_cs);
        return;
    }
    show_bgra_w = 0;
    show_frame_tick = 0;
    LeaveCriticalSection(&show_publish_cs);

    window = show_popup;
    own_release();
    show_popup = NULL;
    show_latched = NULL;
    show_live = 0;
    InterlockedExchange(&show_moved, 0);
    InterlockedExchange(&show_popup_guard, 0);
    if (window && p_DestroyWindow)
        p_DestroyWindow(window);
    else if (window && p_ShowWindow)
        p_ShowWindow(window, 0);
    if (InterlockedIncrement(&closed_logged) <= 4)
        WARN("show-own popup closed after the stream stopped.\n");
}

static void show_take_and_present(void)
{
    static BYTE *local;
    static UINT local_size;
    UINT size, width, height, pitch, active_w, active_h;
    int have = 0;

    EnterCriticalSection(&show_publish_cs);
    if (show_bgra && show_bgra_w && show_bgra_h && show_bgra_pitch)
    {
        size = show_bgra_pitch * show_bgra_h;
        if (local_size < size)
        {
            BYTE *grown = realloc(local, size);

            if (grown)
            {
                local = grown;
                local_size = size;
            }
        }
        if (local && local_size >= size)
        {
            memcpy(local, show_bgra, size);
            width = show_bgra_w;
            height = show_bgra_h;
            pitch = show_bgra_pitch;
            active_w = show_active_w;
            active_h = show_active_h;
            have = 1;
        }
    }
    LeaveCriticalSection(&show_publish_cs);
    if (have)
        show_present_bgra(local, pitch, width, height, active_w, active_h);
}

static DWORD WINAPI show_thread_proc(void *param)
{
    (void)param;
    WARN("show-own thread started.\n");
    for (;;)
    {
        if (show_event)
            WaitForSingleObject(show_event, 50);
        show_pump();
        if (show_popup && show_frame_tick &&
                (DWORD)(GetTickCount() - show_frame_tick) >= SHOW_STOP_MS)
            show_close_popup();
        else
            show_take_and_present();
    }
    return 0;
}

static void show_publish(IDirect3DDevice9 *device, const BYTE *bgra, UINT pitch, UINT width, UINT height)
{
    UINT size;

    if (!bgra || (INT)pitch <= 0 || width < 16 || height < 16 || width > 4096 || height > 4096)
        return;
    InitOnceExecuteOnce(&show_publish_once, show_publish_init, NULL, NULL);
    show_sdk_device = device;
    show_note_cover(device);
    size = pitch * height;
    EnterCriticalSection(&show_publish_cs);
    if (!show_bgra || show_bgra_pitch != pitch || show_bgra_h != height)
    {
        BYTE *grown = realloc(show_bgra, size);

        if (!grown)
        {
            LeaveCriticalSection(&show_publish_cs);
            return;
        }
        show_bgra = grown;
        show_bgra_pitch = pitch;
        show_bgra_h = height;
    }
    show_bgra_w = width;
    show_active_w = (nv12_active_w >= 16 && nv12_active_w <= width) ? nv12_active_w : width;
    show_active_h = (nv12_active_h >= 16 && nv12_active_h <= height) ? nv12_active_h : height;
    memcpy(show_bgra, bgra, size);
    show_frame_tick = GetTickCount();
    LeaveCriticalSection(&show_publish_cs);
    if (show_event)
        SetEvent(show_event);
    if (InterlockedCompareExchange(&show_thread_started, 1, 0) == 0 &&
            !CreateThread(NULL, 0, show_thread_proc, NULL, 0, NULL))
    {
        InterlockedExchange(&show_thread_started, 0);
        WARN("show-own CreateThread error %lu.\n", GetLastError());
    }
}

static void show_video_frame(IDirect3DDevice9 *device, IDirect3DSurface9 *rgb)
{
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT src_lock, dst_lock;
    IDirect3DSurface9 *backbuffer = NULL;
    HWND window;
    HRESULT hr;
    UINT y, row_bytes;
    LONG count;
    static LONG show_count;
    static LONG read_once;

    if (!device || !rgb || !orig_d3d9_present || !orig_d3d9_stretchrect)
        return;
    if (InterlockedCompareExchange(&in_show, 1, 0) != 0)
        return;

    window = show_pick_window(device);
    memset(&desc, 0, sizeof(desc));
    if (!window || FAILED(IDirect3DSurface9_GetDesc(rgb, &desc)) || !own_ensure(window, desc.Width, desc.Height))
    {
        InterlockedExchange(&in_show, 0);
        return;
    }

    memset(&src_lock, 0, sizeof(src_lock));
    memset(&dst_lock, 0, sizeof(dst_lock));
    hr = IDirect3DSurface9_LockRect(rgb, &src_lock, NULL, D3DLOCK_READONLY);
    if (FAILED(hr))
    {
        WARN("show-own lock source %#lx.\n", hr);
        InterlockedExchange(&in_show, 0);
        return;
    }
    hr = IDirect3DSurface9_LockRect(own_stage, &dst_lock, NULL, D3DLOCK_DISCARD);
    if (FAILED(hr))
    {
        IDirect3DSurface9_UnlockRect(rgb);
        WARN("show-own lock stage %#lx.\n", hr);
        InterlockedExchange(&in_show, 0);
        return;
    }
    row_bytes = desc.Width * 4;
    if ((INT)src_lock.Pitch > 0 && row_bytes > (UINT)src_lock.Pitch)
        row_bytes = src_lock.Pitch;
    if ((INT)dst_lock.Pitch > 0 && row_bytes > (UINT)dst_lock.Pitch)
        row_bytes = dst_lock.Pitch;
    for (y = 0; y < desc.Height; ++y)
    {
        BYTE *src_row = (BYTE *)src_lock.pBits + (UINT_PTR)y * src_lock.Pitch;
        BYTE *dst_row = (BYTE *)dst_lock.pBits + (UINT_PTR)y * dst_lock.Pitch;
        UINT x;

        for (x = 0; x < row_bytes; ++x)
            dst_row[x] = src_row[x];
    }
    IDirect3DSurface9_UnlockRect(own_stage);
    IDirect3DSurface9_UnlockRect(rgb);

    hr = IDirect3DDevice9_GetBackBuffer(own_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backbuffer);
    if (SUCCEEDED(hr) && backbuffer)
        hr = orig_d3d9_stretchrect(own_device, own_stage, NULL, backbuffer, NULL, D3DTEXF_LINEAR);
    if (SUCCEEDED(hr) && backbuffer && InterlockedCompareExchange(&read_once, 1, 0) == 0)
        dxva2_read_surface(own_device, backbuffer, "own-lock", "own-grtd");
    if (backbuffer)
        IDirect3DSurface9_Release(backbuffer);
    if (SUCCEEDED(hr))
    {
        hr = orig_d3d9_present(own_device, NULL, NULL, NULL, NULL);
        if (SUCCEEDED(hr))
            show_live = 1;
    }

    count = InterlockedIncrement(&show_count);
    if (count <= 2 || count == 30 || (count % 300) == 0 || (FAILED(hr) && count <= 5))
        WARN("show-own #%ld hr %#lx window %p.\n", count, hr, window);
    InterlockedExchange(&in_show, 0);
}

static HRESULT WINAPI hooked_d3d9_present(IDirect3DDevice9 *device, const RECT *src, const RECT *dst,
        HWND window, const RGNDATA *dirty)
{
    LONG count;
    HWND target;
    HRESULT hr;

    if (show_live && device != own_device)
        return S_OK;
    if (in_show)
        return orig_d3d9_present(device, src, dst, window, dirty);
    count = next_present_count(device);
    target = select_present_target(device, window);

    if (target)
        window = target;
    if (count == 1 || count == 2 || count == 30)
        dxva2_log_present_target(device, count, window);
    hr = orig_d3d9_present(device, src, dst, window, dirty);

    if ((count >= 1 && count <= 4) || FAILED(hr))
        WARN("Present #%ld device %p window %p hr %#lx.\n", count, device, window, hr);
    return hr;
}

static HRESULT WINAPI hooked_d3d9_presentex(IDirect3DDevice9 *device, const RECT *src, const RECT *dst,
        HWND window, const RGNDATA *dirty, DWORD flags)
{
    LONG count;
    HWND target;
    HRESULT hr;

    if (show_live && device != own_device)
        return S_OK;
    if (in_show)
        return orig_d3d9_presentex(device, src, dst, window, dirty, flags);
    count = next_present_count(device);
    target = select_present_target(device, window);

    if (target)
        window = target;
    if (count == 1 || count == 2 || count == 30)
        dxva2_log_present_target(device, count, window);
    hr = orig_d3d9_presentex(device, src, dst, window, dirty, flags);

    if ((count >= 1 && count <= 4) || FAILED(hr))
        WARN("PresentEx #%ld device %p window %p flags %#lx hr %#lx.\n", count, device, window, flags, hr);
    return hr;
}

static HRESULT WINAPI hooked_d3d9_stretchrect(IDirect3DDevice9 *device, IDirect3DSurface9 *src,
        const RECT *src_rect, IDirect3DSurface9 *dst, const RECT *dst_rect, D3DTEXTUREFILTERTYPE filter)
{
    D3DSURFACE_DESC src_desc, dst_desc;
    LONG count = InterlockedIncrement(&d3d9_stretch_count);
    HRESULT hr;

    memset(&src_desc, 0, sizeof(src_desc));
    memset(&dst_desc, 0, sizeof(dst_desc));
    if (src)
        IDirect3DSurface9_GetDesc(src, &src_desc);
    if (dst)
        IDirect3DSurface9_GetDesc(dst, &dst_desc);

    if (src_desc.Format == D3DFMT_NV12 && dst &&
            (dst_desc.Format == D3DFMT_X8R8G8B8 || dst_desc.Format == D3DFMT_A8R8G8B8))
    {
        remember_stretch_dst(device, dst);
        hr = nv12_stretch_rgb(device, src, src_rect, dst, dst_rect, filter);
        if (hr == S_FALSE)
            return orig_d3d9_stretchrect(device, src, src_rect, dst, dst_rect, filter);
        if (SUCCEEDED(hr))
        {
            if (count <= 4)
                WARN("NV12 software blit #%ld %ux%u -> %#x %ux%u.\n", count, src_desc.Width, src_desc.Height,
                        dst_desc.Format, dst_desc.Width, dst_desc.Height);
            return hr;
        }
        WARN("NV12 software blit #%ld failed %#lx, using StretchRect.\n", count, hr);
    }

    hr = orig_d3d9_stretchrect(device, src, src_rect, dst, dst_rect, filter);
    if (count <= 4 || FAILED(hr))
        WARN("StretchRect #%ld src %#x %ux%u dst %#x %ux%u hr %#lx.\n", count, src_desc.Format,
                src_desc.Width, src_desc.Height, dst_desc.Format, dst_desc.Width, dst_desc.Height, hr);
    return hr;
}

static void hook_d3d9_device(IDirect3DDevice9 *device)
{
    void **vtbl;
    DWORD old = 0;
    static LONG hooked;

    if (!device || InterlockedCompareExchange(&hooked, 1, 0) != 0)
        return;

    vtbl = *(void ***)device;
    if (!VirtualProtect(vtbl, 122 * sizeof(*vtbl), PAGE_EXECUTE_READWRITE, &old))
    {
        WARN("Failed to hook D3D9 device %p, error %lu.\n", device, GetLastError());
        InterlockedExchange(&hooked, 0);
        return;
    }

    orig_d3d9_present = vtbl[17];
    orig_d3d9_stretchrect = vtbl[34];
    orig_d3d9_colorfill = vtbl[35];
    orig_d3d9_setrt = vtbl[37];
    orig_d3d9_clear = vtbl[43];
    orig_d3d9_drawprim = vtbl[81];
    orig_d3d9_drawidx = vtbl[82];
    orig_d3d9_drawprimup = vtbl[83];
    orig_d3d9_drawidxup = vtbl[84];
    orig_d3d9_presentex = vtbl[121];
    vtbl[17] = hooked_d3d9_present;
    vtbl[34] = hooked_d3d9_stretchrect;
    vtbl[35] = hooked_d3d9_colorfill;
    vtbl[37] = hooked_d3d9_setrt;
    vtbl[43] = hooked_d3d9_clear;
    vtbl[81] = hooked_d3d9_drawprim;
    vtbl[82] = hooked_d3d9_drawidx;
    vtbl[83] = hooked_d3d9_drawprimup;
    vtbl[84] = hooked_d3d9_drawidxup;
    vtbl[121] = hooked_d3d9_presentex;
    VirtualProtect(vtbl, 122 * sizeof(*vtbl), old, &old);
    WARN("Hooked D3D9 Present/StretchRect/PresentEx on %p. show-own-embed-crop enabled.\n", device);
}

static HRESULT WINAPI device_manager_ResetDevice(IDirect3DDeviceManager9 *iface, IDirect3DDevice9 *device,
        UINT token)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    size_t i;

    TRACE("%p, %p, %#x.\n", iface, device, token);

    if (token != manager->token)
        return E_INVALIDARG;

    EnterCriticalSection(&manager->cs);
    if (manager->device)
    {
        for (i = 0; i < manager->count; ++i)
        {
            if (manager->handles[i].state_block)
                IDirect3DStateBlock9_Release(manager->handles[i].state_block);
            manager->handles[i].state_block = NULL;
            manager->handles[i].flags |= HANDLE_FLAG_INVALID;
        }
        manager->locking_handle = NULL;
        IDirect3DDevice9_Release(manager->device);
    }
    manager->device = device;
    IDirect3DDevice9_AddRef(manager->device);
    LeaveCriticalSection(&manager->cs);

    hook_d3d9_device(device);
    WakeAllConditionVariable(&manager->lock);

    return S_OK;
}

static HRESULT WINAPI device_manager_OpenDeviceHandle(IDirect3DDeviceManager9 *iface, HANDLE *hdevice)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr = S_OK;
    size_t i;

    TRACE("%p, %p.\n", iface, hdevice);

    *hdevice = NULL;

    EnterCriticalSection(&manager->cs);
    if (!manager->device)
        hr = DXVA2_E_NOT_INITIALIZED;
    else
    {
        for (i = 0; i < manager->count; ++i)
        {
            if (!(manager->handles[i].flags & HANDLE_FLAG_OPEN))
            {
                manager->handles[i].flags |= HANDLE_FLAG_OPEN;
                *hdevice = ULongToHandle(i + 1);
                break;
            }
        }

        if (dxva_array_reserve((void **)&manager->handles, &manager->capacity, manager->count + 1,
                sizeof(*manager->handles)))
        {
            *hdevice = ULongToHandle(manager->count + 1);
            manager->handles[manager->count].flags = HANDLE_FLAG_OPEN;
            manager->handles[manager->count].state_block = NULL;
            manager->count++;
        }
        else
            hr = E_OUTOFMEMORY;
    }
    LeaveCriticalSection(&manager->cs);

    return hr;
}

static HRESULT device_manager_get_handle_index(struct device_manager *manager, HANDLE hdevice, size_t *idx)
{
    if (!hdevice || hdevice > ULongToHandle(manager->count))
        return E_HANDLE;
    *idx = (ULONG_PTR)hdevice - 1;
    return S_OK;
}

static HRESULT WINAPI device_manager_CloseDeviceHandle(IDirect3DDeviceManager9 *iface, HANDLE hdevice)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr;
    size_t idx;

    TRACE("%p, %p.\n", iface, hdevice);

    EnterCriticalSection(&manager->cs);
    if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
    {
        if (manager->handles[idx].flags & HANDLE_FLAG_OPEN)
        {
            if (manager->locking_handle == hdevice)
                manager->locking_handle = NULL;
            manager->handles[idx].flags = 0;
            if (idx == manager->count - 1)
                manager->count--;
            if (manager->handles[idx].state_block)
                IDirect3DStateBlock9_Release(manager->handles[idx].state_block);
            manager->handles[idx].state_block = NULL;
        }
        else
            hr = E_HANDLE;
    }
    LeaveCriticalSection(&manager->cs);

    WakeAllConditionVariable(&manager->lock);

    return hr;
}

static HRESULT WINAPI device_manager_TestDevice(IDirect3DDeviceManager9 *iface, HANDLE hdevice)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr;
    size_t idx;

    TRACE("%p, %p.\n", iface, hdevice);

    EnterCriticalSection(&manager->cs);
    if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
    {
        unsigned int flags = manager->handles[idx].flags;

        if (flags & HANDLE_FLAG_INVALID)
            hr = DXVA2_E_NEW_VIDEO_DEVICE;
        else if (!(flags & HANDLE_FLAG_OPEN))
            hr = E_HANDLE;
    }
    LeaveCriticalSection(&manager->cs);

    return hr;
}

static HRESULT WINAPI device_manager_LockDevice(IDirect3DDeviceManager9 *iface, HANDLE hdevice,
        IDirect3DDevice9 **device, BOOL block)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr;
    size_t idx;

    TRACE("%p, %p, %p, %d.\n", iface, hdevice, device, block);

    EnterCriticalSection(&manager->cs);
    if (!manager->device)
        hr = DXVA2_E_NOT_INITIALIZED;
    else if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
    {
        if (manager->locking_handle && !block)
            hr = DXVA2_E_VIDEO_DEVICE_LOCKED;
        else
        {
            while (manager->locking_handle && block)
            {
                SleepConditionVariableCS(&manager->lock, &manager->cs, INFINITE);
            }

            if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
            {
                if (manager->handles[idx].flags & HANDLE_FLAG_INVALID)
                    hr = DXVA2_E_NEW_VIDEO_DEVICE;
                else
                {
                    if (manager->handles[idx].state_block)
                    {
                        if (FAILED(IDirect3DStateBlock9_Apply(manager->handles[idx].state_block)))
                            WARN("Failed to apply state.\n");
                        IDirect3DStateBlock9_Release(manager->handles[idx].state_block);
                        manager->handles[idx].state_block = NULL;
                    }
                    *device = manager->device;
                    IDirect3DDevice9_AddRef(*device);
                    manager->locking_handle = hdevice;
                }
            }
        }
    }
    LeaveCriticalSection(&manager->cs);

    return hr;
}

static HRESULT WINAPI device_manager_UnlockDevice(IDirect3DDeviceManager9 *iface, HANDLE hdevice, BOOL savestate)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr;
    size_t idx;

    TRACE("%p, %p, %d.\n", iface, hdevice, savestate);

    EnterCriticalSection(&manager->cs);

    if (hdevice != manager->locking_handle)
        hr = E_INVALIDARG;
    else if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
    {
        manager->locking_handle = NULL;
        if (savestate)
            IDirect3DDevice9_CreateStateBlock(manager->device, D3DSBT_ALL, &manager->handles[idx].state_block);
    }

    LeaveCriticalSection(&manager->cs);

    WakeAllConditionVariable(&manager->lock);

    return hr;
}

static HRESULT WINAPI device_manager_GetVideoService(IDirect3DDeviceManager9 *iface, HANDLE hdevice, REFIID riid,
        void **obj)
{
    struct device_manager *manager = impl_from_IDirect3DDeviceManager9(iface);
    HRESULT hr;
    size_t idx;

    TRACE("%p, %p, %s, %p.\n", iface, hdevice, debugstr_guid(riid), obj);

    EnterCriticalSection(&manager->cs);
    if (SUCCEEDED(hr = device_manager_get_handle_index(manager, hdevice, &idx)))
    {
        unsigned int flags = manager->handles[idx].flags;

        if (flags & HANDLE_FLAG_INVALID)
            hr = DXVA2_E_NEW_VIDEO_DEVICE;
        else if (!(flags & HANDLE_FLAG_OPEN))
            hr = E_HANDLE;
        else
            hr = IDirectXVideoProcessorService_QueryInterface(&manager->IDirectXVideoProcessorService_iface,
                    riid, obj);
    }
    LeaveCriticalSection(&manager->cs);

    return hr;
}

static const IDirect3DDeviceManager9Vtbl device_manager_vtbl =
{
    device_manager_QueryInterface,
    device_manager_AddRef,
    device_manager_Release,
    device_manager_ResetDevice,
    device_manager_OpenDeviceHandle,
    device_manager_CloseDeviceHandle,
    device_manager_TestDevice,
    device_manager_LockDevice,
    device_manager_UnlockDevice,
    device_manager_GetVideoService,
};

BOOL WINAPI CapabilitiesRequestAndCapabilitiesReply( HMONITOR monitor, LPSTR buffer, DWORD length )
{
    FIXME("%p, %p, %ld: stub.\n", monitor, buffer, length);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

HRESULT WINAPI DXVA2CreateDirect3DDeviceManager9(UINT *token, IDirect3DDeviceManager9 **manager)
{
    struct device_manager *object;

    TRACE("%p, %p.\n", token, manager);

    *manager = NULL;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    object->IDirect3DDeviceManager9_iface.lpVtbl = &device_manager_vtbl;
    object->IDirectXVideoProcessorService_iface.lpVtbl = &device_manager_processor_service_vtbl;
    object->IDirectXVideoDecoderService_iface.lpVtbl = &device_manager_decoder_service_vtbl;
    object->refcount = 1;
    object->token = GetTickCount();
    InitializeCriticalSection(&object->cs);
    InitializeConditionVariable(&object->lock);

    *token = object->token;
    *manager = &object->IDirect3DDeviceManager9_iface;

    return S_OK;
}

HRESULT WINAPI DXVA2CreateVideoService(IDirect3DDevice9 *device, REFIID riid, void **obj)
{
    IDirect3DDeviceManager9 *manager;
    HANDLE handle;
    HRESULT hr;
    UINT token;

    TRACE("%p, %s, %p.\n", device, debugstr_guid(riid), obj);

    if (FAILED(hr = DXVA2CreateDirect3DDeviceManager9(&token, &manager)))
        return hr;

    if (FAILED(hr = IDirect3DDeviceManager9_ResetDevice(manager, device, token)))
        goto done;

    if (FAILED(hr = IDirect3DDeviceManager9_OpenDeviceHandle(manager, &handle)))
        goto done;

    hr = IDirect3DDeviceManager9_GetVideoService(manager, handle, riid, obj);
    IDirect3DDeviceManager9_CloseDeviceHandle(manager, handle);

done:
    IDirect3DDeviceManager9_Release(manager);

    return hr;
}

BOOL WINAPI DegaussMonitor( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI DestroyPhysicalMonitor( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI DestroyPhysicalMonitors( DWORD arraySize, LPPHYSICAL_MONITOR array )
{
    FIXME("%lu, %p: stub.\n", arraySize, array);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetCapabilitiesStringLength( HMONITOR monitor, LPDWORD length )
{
    FIXME("(%p, %p): stub\n", monitor, length);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorBrightness( HMONITOR monitor, LPDWORD minimum, LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, %p, %p, %p): stub\n", monitor, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorCapabilities( HMONITOR monitor, LPDWORD capabilities, LPDWORD temperatures )
{
    FIXME("(%p, %p, %p): stub\n", monitor, capabilities, temperatures);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}


BOOL WINAPI GetMonitorColorTemperature( HMONITOR monitor, LPMC_COLOR_TEMPERATURE temperature )
{
    FIXME("(%p, %p): stub\n", monitor, temperature);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorContrast( HMONITOR monitor, LPDWORD minimum, LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, %p, %p, %p): stub\n", monitor, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorDisplayAreaPosition( HMONITOR monitor, MC_POSITION_TYPE type, LPDWORD minimum,
                                           LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, 0x%x, %p, %p, %p): stub\n", monitor, type, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorDisplayAreaSize( HMONITOR monitor, MC_SIZE_TYPE type, LPDWORD minimum,
                                       LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, 0x%x, %p, %p, %p): stub\n", monitor, type, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorRedGreenOrBlueDrive( HMONITOR monitor, MC_DRIVE_TYPE type, LPDWORD minimum,
                                           LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, 0x%x, %p, %p, %p): stub\n", monitor, type, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorRedGreenOrBlueGain( HMONITOR monitor, MC_GAIN_TYPE type, LPDWORD minimum,
                                          LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, 0x%x, %p, %p, %p): stub\n", monitor, type, minimum, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetMonitorTechnologyType( HMONITOR monitor, LPMC_DISPLAY_TECHNOLOGY_TYPE type )
{
    FIXME("(%p, %p): stub\n", monitor, type);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetNumberOfPhysicalMonitorsFromHMONITOR( HMONITOR monitor, LPDWORD number )
{
    FIXME("(%p, %p): stub\n", monitor, number);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

HRESULT WINAPI GetNumberOfPhysicalMonitorsFromIDirect3DDevice9( IDirect3DDevice9 *device, LPDWORD number )
{
    FIXME("(%p, %p): stub\n", device, number);

    return E_NOTIMPL;
}

BOOL WINAPI GetPhysicalMonitorsFromHMONITOR( HMONITOR monitor, DWORD arraySize, LPPHYSICAL_MONITOR array )
{
    FIXME("%p, %lu, %p: stub.\n", monitor, arraySize, array);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

HRESULT WINAPI GetPhysicalMonitorsFromIDirect3DDevice9( IDirect3DDevice9 *device, DWORD arraySize, LPPHYSICAL_MONITOR array )
{
    FIXME("%p, %lu, %p: stub.\n", device, arraySize, array);

    return E_NOTIMPL;
}

BOOL WINAPI GetTimingReport( HMONITOR monitor, LPMC_TIMING_REPORT timingReport )
{
    FIXME("(%p, %p): stub\n", monitor, timingReport);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI GetVCPFeatureAndVCPFeatureReply( HMONITOR monitor, BYTE vcpCode, LPMC_VCP_CODE_TYPE pvct,
                                             LPDWORD current, LPDWORD maximum )
{
    FIXME("(%p, 0x%02x, %p, %p, %p): stub\n", monitor, vcpCode, pvct, current, maximum);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

HRESULT WINAPI OPMGetVideoOutputsFromHMONITOR( HMONITOR monitor, /* OPM_VIDEO_OUTPUT_SEMANTICS */ int vos,
                                               ULONG *numVideoOutputs, /* IOPMVideoOutput */ void ***videoOutputs )
{
    FIXME("(%p, 0x%x, %p, %p): stub\n", monitor, vos, numVideoOutputs, videoOutputs);

    return E_NOTIMPL;
}

HRESULT WINAPI OPMGetVideoOutputsFromIDirect3DDevice9Object( IDirect3DDevice9 *device, /* OPM_VIDEO_OUTPUT_SEMANTICS */ int vos,
                                                             ULONG *numVideoOutputs,  /* IOPMVideoOutput */ void ***videoOutputs )
{
    FIXME("(%p, 0x%x, %p, %p): stub\n", device, vos, numVideoOutputs, videoOutputs);

    return E_NOTIMPL;
}

BOOL WINAPI RestoreMonitorFactoryColorDefaults( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI RestoreMonitorFactoryDefaults( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SaveCurrentMonitorSettings( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SaveCurrentSettings( HMONITOR monitor )
{
    FIXME("(%p): stub\n", monitor);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorBrightness( HMONITOR monitor, DWORD brightness )
{
    FIXME("%p, %#lx: stub.\n", monitor, brightness);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorColorTemperature( HMONITOR monitor, MC_COLOR_TEMPERATURE temperature )
{
    FIXME("(%p, 0x%x): stub\n", monitor, temperature);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorContrast( HMONITOR monitor, DWORD contrast )
{
    FIXME("%p, %#lx: stub.\n", monitor, contrast);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorDisplayAreaPosition( HMONITOR monitor, MC_POSITION_TYPE type, DWORD position )
{
    FIXME("%p, 0x%x, %#lx: stub.\n", monitor, type, position);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorDisplayAreaSize( HMONITOR monitor, MC_SIZE_TYPE type, DWORD size )
{
    FIXME("%p, 0x%x, %#lx: stub.\n", monitor, type, size);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorRedGreenOrBlueDrive( HMONITOR monitor, MC_DRIVE_TYPE type, DWORD drive )
{
    FIXME("%p, 0x%x, %#lx: stub.\n", monitor, type, drive);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetMonitorRedGreenOrBlueGain( HMONITOR monitor, MC_GAIN_TYPE type, DWORD gain )
{
    FIXME("%p, 0x%x, %#lx: stub.\n", monitor, type, gain);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

BOOL WINAPI SetVCPFeature( HMONITOR monitor, BYTE vcpCode, DWORD value )
{
    FIXME("%p, 0x%02x, %#lx: stub.\n", monitor, vcpCode, value);

    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}


HRESULT WINAPI DXVAHD_CreateDevice(IDirect3DDevice9Ex *d3d9_device, const DXVAHD_CONTENT_DESC *desc,
        DXVAHD_DEVICE_USAGE usage, PDXVAHDSW_Plugin plugin, IDXVAHD_Device **device)
{
    FIXME("d3d9_device %p, desc %p, usage %u, plugin %p, device %p, stub!\n", d3d9_device, desc, usage, plugin, device);

    return E_NOTIMPL;
}
