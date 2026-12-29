// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
// Bindless descriptor tables and console descriptor/sampler helpers included from d3d12_xs_shim.cpp.

// ---------------------------------------------------------------------------
// C2: bindless descriptor tables and root signature remapping
// ---------------------------------------------------------------------------
//
// A console root signature is not written the way a host one is: a bindless
// table is a window of the shader-visible heap that the title indexes into
// freely, and its root parameters name the console's registers directly. The
// host wants a descriptor table over a fixed register range and a GPU handle
// published at draw time.
//
// So a console signature is remapped once, when it is made (the plan below
// keeps the console's slot order, so a title's
// `SetGraphicsRootDescriptorTable(n, ...)` reaches the parameter it named), and
// its parameters are bound as the title binds them. Nothing is published on the
// host until a draw or a dispatch actually needs it, and a heap that was
// written since a table was bound is resolved again before that draw or
// dispatch runs.

// The DWORDs one host root parameter costs against the host's documented
// 64-DWORD root signature budget: one per 32-bit constant, one per descriptor
// table, and two per root descriptor.
static uint32_t RootParameterCost(uint32_t kind, uint32_t num_32bit_values) {
    switch (kind) {
        case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
            return num_32bit_values;
        case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
            return 1u;
        default:
            return 2u;
    }
}

// Issue #1226: the descriptor class of a console descriptor-table parameter, so
// the direct root-signature binding planner can decide whether its table is a
// one-register promotion candidate. A sampler table has no root descriptor form.
static bool TableRangeReflectedClass(uint32_t range_type,
                                     blackwall::gpu::rootbinding::ReflectedClass& out) {
    using blackwall::gpu::rootbinding::ReflectedClass;
    switch (range_type) {
        case D3D12XBOX_DESCRIPTOR_RANGE_CBV: out = ReflectedClass::kCbv; return true;
        case D3D12XBOX_DESCRIPTOR_RANGE_SRV: out = ReflectedClass::kSrv; return true;
        case D3D12XBOX_DESCRIPTOR_RANGE_UAV: out = ReflectedClass::kUav; return true;
        case D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER: out = ReflectedClass::kSampler; return true;
        default: return false;
    }
}

// One table parameter as the planner's reflected binding: its register range
// span is the descriptor count. A constant-buffer table is a root descriptor
// candidate; an SRV or UAV table is left on the descriptor-table path because
// its descriptor may be a typed buffer or a texture, neither of which has a
// root descriptor form. A table whose range spans more than one descriptor, or
// a sampler table, is refused by the planner and kept on the table path.
static blackwall::gpu::rootbinding::ReflectedBinding ReflectedBindingForTable(
    uint32_t range_type, uint32_t space, uint32_t base_register, uint32_t count,
    uint32_t visibility) {
    using blackwall::gpu::rootbinding::ReflectedBinding;
    using blackwall::gpu::rootbinding::ReflectedClass;
    using blackwall::gpu::rootbinding::ReflectedViewShape;
    ReflectedBinding binding;
    if (!TableRangeReflectedClass(range_type, binding.cls)) binding.cls = ReflectedClass::kCbv;
    binding.space = space;
    binding.base_register = base_register;
    binding.count = count;
    binding.visibility = visibility;
    binding.byte_size = 1;
    binding.view_shape = binding.cls == ReflectedClass::kCbv
                             ? ReflectedViewShape::kConstantBuffer
                             : ReflectedViewShape::kTypedBuffer;
    return binding;
}

// The register class a parameter binds into, and the register window it covers,
// so that two parameters of one signature cannot claim the same register. A
// bindless table claims the registers its entry count spans, because that is
// the range the host table is declared over.
static bool RootParameterRegisterWindow(const D3D12XBOX_ROOT_PARAMETER_DESC& p,
                                        uint32_t& out_class,
                                        uint32_t& out_begin,
                                        uint32_t& out_end) {
    uint32_t span = 1u;
    switch (p.Kind) {
        case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
            out_class = 0u;  // the b registers
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            out_class = 1u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            out_class = 2u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
            out_class = 3u;
            break;
        case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
            switch (p.RangeType) {
                case D3D12XBOX_DESCRIPTOR_RANGE_CBV: out_class = 1u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_SRV: out_class = 2u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_UAV: out_class = 3u; break;
                case D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER: out_class = 4u; break;
                default: return false;
            }
            span = p.NumDescriptors;
            break;
        default:
            return false;
    }
    if (span == 0u || p.ShaderRegister > 0xFFFFFFFFu - span) {
        return false;
    }
    out_begin = p.ShaderRegister;
    out_end = p.ShaderRegister + span;
    return true;
}

int32_t D3D12XboxPlanBindlessRootSignature(
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    D3D12XBOX_ROOT_PARAMETER_REMAP* remaps,
    uint32_t capacity,
    D3D12XBOX_ROOT_SIGNATURE_PLAN* out_plan,
    uint32_t* out_bad_parameter) {
    if (out_bad_parameter) {
        *out_bad_parameter = 0xFFFFFFFFu;
    }
    if (!desc || !out_plan || !desc->Parameters) {
        return -1;
    }
    if (desc->NumParameters == 0 || desc->NumParameters > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        return -1;
    }
    // The per-parameter remap is optional (a caller that only wants the totals
    // and the refusals passes none), but a caller that asks for it gets all of
    // it or none.
    if (remaps != nullptr) {
        if (capacity < desc->NumParameters) {
            return -1;
        }
    } else if (capacity != 0) {
        return -1;
    }

    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    plan.NumParameters = desc->NumParameters;
    plan.FirstUavRootDescriptor = 0xFFFFFFFFu;

    // A parameter the host cannot take names itself: every refusal below
    // reports its index, so a title's own signature can be pointed at.
    const auto fail = [&](uint32_t index) {
        if (out_bad_parameter) {
            *out_bad_parameter = index;
        }
        return -1;
    };

    uint32_t total_cost = 0;
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        const D3D12XBOX_ROOT_PARAMETER_DESC& p = desc->Parameters[i];
        if (p.Flags != 0u) {
            return fail(i);
        }
        // The host's own shader visibilities end at mesh shaders; a value past
        // them is not one the host will take.
        if (p.Visibility > 7u) {
            return fail(i);
        }

        D3D12XBOX_ROOT_PARAMETER_REMAP r{};
        r.HostSlot = i;  // the console's parameter order is the host's slot order
        r.Kind = p.Kind;
        r.ShaderRegister = p.ShaderRegister;
        r.RegisterSpace = p.RegisterSpace;

        switch (p.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                if (p.Num32BitValues == 0u || p.Num32BitValues > D3D12XBOX_ROOT_CONSTANTS_MAX) {
                    return fail(i);
                }
                r.HostType = static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
                r.NumDescriptors = p.Num32BitValues;
                plan.Total32BitValues += p.Num32BitValues;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                r.HostType = p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_CBV
                                 ? static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_CBV)
                                 : (p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_SRV
                                        ? static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_SRV)
                                        : static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_UAV));
                r.NumDescriptors = 1u;
                plan.NumRootDescriptors += 1u;
                if (p.Kind == D3D12XBOX_ROOT_PARAMETER_KIND_UAV &&
                    plan.FirstUavRootDescriptor == 0xFFFFFFFFu) {
                    plan.FirstUavRootDescriptor = i;
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE:
                if (p.NumDescriptors == 0u) {
                    return fail(i);
                }
                if (p.RangeType > D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER) {
                    return fail(i);
                }
                if (p.BaseDescriptor > 0xFFFFFFFFu - p.NumDescriptors) {
                    return fail(i);
                }
                // A sampler table comes from the sampler heap and a CBV/SRV/UAV
                // table from the view heap: the host's two heaps hold
                // descriptors of different sizes, so a table cannot be resolved
                // from the wrong one.
                if ((p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER) !=
                    (p.HeapType == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
                    return fail(i);
                }
                if (p.HeapType != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                    p.HeapType != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    return fail(i);
                }
                r.HostType = static_cast<uint32_t>(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
                r.RangeType = p.RangeType;
                r.HeapType = p.HeapType;
                r.BaseDescriptor = p.BaseDescriptor;
                r.NumDescriptors = p.NumDescriptors;
                plan.NumTables += 1u;
                if (p.HeapType == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    plan.NumTablesFromSamplerHeap += 1u;
                } else {
                    plan.NumTablesFromViewHeap += 1u;
                }
                break;
            default:
                return fail(i);
        }

        uint32_t cls = 0u;
        uint32_t begin = 0u;
        uint32_t end = 0u;
        if (!RootParameterRegisterWindow(p, cls, begin, end)) {
            return fail(i);
        }
        r.Cost = RootParameterCost(p.Kind, p.Num32BitValues);
        total_cost += r.Cost;
        if (total_cost > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
            return fail(i);
        }
        if (remaps != nullptr) {
            remaps[i] = r;
        }
    }

    // Two parameters of the same kind and space whose register windows overlap
    // cannot both be bound: the host would read the second over the first.
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        uint32_t class_i = 0u;
        uint32_t begin_i = 0u;
        uint32_t end_i = 0u;
        if (!RootParameterRegisterWindow(desc->Parameters[i], class_i, begin_i, end_i)) {
            return fail(i);
        }
        for (uint32_t j = i + 1u; j < desc->NumParameters; ++j) {
            uint32_t class_j = 0u;
            uint32_t begin_j = 0u;
            uint32_t end_j = 0u;
            if (!RootParameterRegisterWindow(desc->Parameters[j], class_j, begin_j, end_j)) {
                return fail(j);
            }
            if (class_i != class_j ||
                desc->Parameters[i].RegisterSpace != desc->Parameters[j].RegisterSpace) {
                continue;
            }
            if (begin_i < end_j && begin_j < end_i) {
                return fail(j);
            }
        }
    }

    plan.Cost = total_cost;
    *out_plan = plan;
    return 0;
}

// Issue #772: a small upload buffer holding one table's indirection metadata
// words, written once when the table is bound. The binding keeps the resource
// alive for as long as it names it. The width is rounded up to 256 bytes so the
// host accepts it whatever the word count.
#if defined(_WIN32)
static bool CreateTableMetadataUploadBuffer(ID3D12Device* native,
                                            const std::vector<std::uint32_t>& words,
                                            ID3D12Resource** out_buffer,
                                            uint64_t* out_gpu_address) {
    if (!native || words.empty() || !out_buffer || !out_gpu_address) return false;
    *out_buffer = nullptr;
    *out_gpu_address = 0;
    const uint64_t byte_count =
        (static_cast<uint64_t>(words.size()) * sizeof(std::uint32_t) + 255ull) & ~255ull;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = byte_count;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    if (FAILED(native->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&buffer))) ||
        buffer == nullptr) {
        if (buffer) buffer->Release();
        return false;
    }
    const D3D12_RANGE read_range{0, 0};
    void* mapped = nullptr;
    if (FAILED(buffer->Map(0, &read_range, &mapped)) || !mapped) {
        buffer->Release();
        return false;
    }
    std::memcpy(mapped, words.data(),
                static_cast<size_t>(words.size()) * sizeof(std::uint32_t));
    const D3D12_RANGE written_range{0, static_cast<SIZE_T>(byte_count)};
    buffer->Unmap(0, &written_range);
    uint64_t gpu_address = buffer->GetGPUVirtualAddress();
    if (gpu_address == 0) {
        buffer->Release();
        return false;
    }
    *out_buffer = buffer;
    *out_gpu_address = gpu_address;
    return true;
}
#endif

int32_t D3D12XboxCreateBindlessRootSignature(
    uint64_t device_handle,
    const D3D12XBOX_BINDLESS_ROOT_SIGNATURE_DESC* desc,
    uint64_t* out_root_sig_handle) {
    if (!desc || !out_root_sig_handle) {
        return -1;
    }
    *out_root_sig_handle = 0;

    // The console's own count is untrusted, so it is bounded here, before any
    // array is sized from it: a count past the host's 64-DWORD root signature
    // budget names a signature the host could not take anyway, and sizing a
    // vector from it would ask the process for that many remaps. The plan below
    // applies the same limit, but only after this allocation has happened.
    if (desc->NumParameters == 0u ||
        desc->NumParameters > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        return -1;
    }

    // The plan is a decision over plain values, so it is made before the device
    // is held and before any host signature is built from it.
    std::vector<D3D12XBOX_ROOT_PARAMETER_REMAP> remaps(desc->NumParameters);
    D3D12XBOX_ROOT_SIGNATURE_PLAN plan{};
    if (D3D12XboxPlanBindlessRootSignature(desc, remaps.data(),
                                           static_cast<uint32_t>(remaps.size()), &plan,
                                           nullptr) != 0) {
        return -1;
    }

    // Issue #1226: a one-register non-sampler table parameter is a promotion
    // candidate for a root descriptor its own slot hosts. The plan is built
    // only when the switch is armed; with it off every table keeps its
    // descriptor-table parameter and no plan is asked for. Each promotion adds
    // one DWORD to the signature budget because a root descriptor costs two
    // where a table costs one.
    std::vector<uint8_t> promoted_params(desc->NumParameters, 0u);
    if (blackwall::gpu::rootbinding::RootBindingPromotionEnabled()) {
        uint32_t current_cost = plan.Cost;
        for (uint32_t i = 0; i < desc->NumParameters; ++i) {
            const D3D12XBOX_ROOT_PARAMETER_DESC& p = desc->Parameters[i];
            if (p.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_TABLE ||
                p.RangeType != D3D12XBOX_DESCRIPTOR_RANGE_CBV) {
                continue;
            }
            if (p.NumDescriptors != 1u || current_cost + 1u > D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
                continue;
            }
            blackwall::gpu::rootbinding::PromotionOptions options;
            options.enabled = true;
            options.reserved_cost_dwords = current_cost - 1u;
            const blackwall::gpu::rootbinding::ReflectedBinding binding =
                ReflectedBindingForTable(p.RangeType, p.RegisterSpace, p.ShaderRegister,
                                         p.NumDescriptors, p.Visibility);
            const blackwall::gpu::rootbinding::PromotionPlan promotion =
                blackwall::gpu::rootbinding::PlanRootBindingPromotion(&binding, 1u, options);
            if (promotion.promoted.size() == 1u) {
                promoted_params[i] = 1u;
                current_cost += 1u;
            }
        }
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<RootSignatureEntry>();
    // Issue #772: the host parameter the table-indirection metadata buffer is
    // bound at. It is appended after the console's own parameters when the
    // switch is armed and the signature names a table, so no console parameter
    // index moves; -1 keeps every other signature unchanged.
    int32_t metadata_param_idx = -1;

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    // One range per table, reserved up front: the root parameters point into
    // this array, so it must not grow while they are being filled.
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
    ranges.reserve(plan.NumTables);
    std::vector<D3D12_ROOT_PARAMETER> params(desc->NumParameters);
    for (uint32_t i = 0; i < desc->NumParameters; ++i) {
        const D3D12XBOX_ROOT_PARAMETER_DESC& p = desc->Parameters[i];
        const D3D12XBOX_ROOT_PARAMETER_REMAP& r = remaps[i];
        D3D12_ROOT_PARAMETER cp{};
        cp.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(r.HostType);
        cp.ShaderVisibility = p.Visibility == 0u
                                  ? D3D12_SHADER_VISIBILITY_ALL
                                  : static_cast<D3D12_SHADER_VISIBILITY>(p.Visibility);
        switch (p.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                cp.Constants.ShaderRegister = p.ShaderRegister;
                cp.Constants.RegisterSpace = p.RegisterSpace;
                cp.Constants.Num32BitValues = p.Num32BitValues;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                cp.Descriptor.ShaderRegister = p.ShaderRegister;
                cp.Descriptor.RegisterSpace = p.RegisterSpace;
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE: {
                // Issue #1226: a promoted one-register table is a root
                // descriptor of the same class at the same host slot.
                if (promoted_params[i] != 0u) {
                    cp.ParameterType =
                        p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_CBV
                            ? D3D12_ROOT_PARAMETER_TYPE_CBV
                            : (p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SRV
                                   ? D3D12_ROOT_PARAMETER_TYPE_SRV
                                   : D3D12_ROOT_PARAMETER_TYPE_UAV);
                    cp.Descriptor.ShaderRegister = p.ShaderRegister;
                    cp.Descriptor.RegisterSpace = p.RegisterSpace;
                    break;
                }
                D3D12_DESCRIPTOR_RANGE range{};
                range.RangeType = p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SAMPLER
                                      ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER
                                      : (p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_CBV
                                             ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                                             : (p.RangeType == D3D12XBOX_DESCRIPTOR_RANGE_SRV
                                                    ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                                                    : D3D12_DESCRIPTOR_RANGE_TYPE_UAV));
                // The console's table is a window of the heap that the title
                // indexes by entry; the host's range is that many registers of
                // the same kind, starting at the register the console named.
                range.NumDescriptors = p.NumDescriptors;
                range.BaseShaderRegister = p.ShaderRegister;
                range.RegisterSpace = p.RegisterSpace;
                range.OffsetInDescriptorsFromTableStart = 0;
                ranges.push_back(range);
                cp.DescriptorTable.NumDescriptorRanges = 1;
                cp.DescriptorTable.pDescriptorRanges = &ranges.back();
                break;
            }
            default:
                return -1;
        }
        params[i] = cp;
    }

    // Issue #772: the metadata root parameter is an SRV root descriptor at
    // t253, space 0, costing two DWORDs of the host's 64-DWORD budget. A
    // signature whose table would push the budget past the limit keeps its
    // console parameters alone and gets no metadata parameter.
    if (TableIndirectionMetadataArmed() && plan.NumTables > 0u &&
        plan.Cost + 2u <= D3D12XBOX_ROOT_SIGNATURE_COST_LIMIT) {
        metadata_param_idx = static_cast<int32_t>(desc->NumParameters);
        D3D12_ROOT_PARAMETER mp{};
        mp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        mp.Descriptor.ShaderRegister =
            blackwall::gpu::d3d12x::kTableIndirectionMetadataRegister;
        mp.Descriptor.RegisterSpace =
            blackwall::gpu::d3d12x::kTableIndirectionMetadataRegisterSpace;
        mp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(mp);
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = static_cast<UINT>(params.size());
    rs_desc.pParameters = params.empty() ? nullptr : params.data();
    rs_desc.NumStaticSamplers = 0;
    rs_desc.pStaticSamplers = nullptr;
    rs_desc.Flags = desc->Flags
                        ? static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(desc->Flags)
                        : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* sig_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    HRESULT hr = GuardedSerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                                 &sig_blob, &err_blob,
                                                 "CreateRootSignatureSerialize");
    if (err_blob) err_blob->Release();
    if (FAILED(hr) || !sig_blob) {
        if (sig_blob) sig_blob->Release();
        return static_cast<int32_t>(hr);
    }
    hr = native_dev->CreateRootSignature(
        0,
        sig_blob->GetBufferPointer(),
        sig_blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&entry->native));
    // The digest of the signature the host was given, which names the pipeline
    // library entries built against it (stage C3).
    entry->blob_digest = CacheDigest(sig_blob->GetBufferPointer(), sig_blob->GetBufferSize());
    entry->lift_contract_digest = blackwall::HashShaderBytes(
        static_cast<const uint8_t*>(sig_blob->GetBufferPointer()), sig_blob->GetBufferSize());
    sig_blob->Release();
    if (FAILED(hr) || !entry->native) {
        return static_cast<int32_t>(hr);
    }
#endif

    entry->bindless = true;
    entry->uses_descriptor_table = plan.NumTables > 0u;
    entry->table_indirection_param_idx = metadata_param_idx;
    entry->promoted_params = promoted_params;
    entry->remap = remaps;
    entry->bindings.resize(remaps.size());
    entry->uav0_param_idx = plan.FirstUavRootDescriptor == 0xFFFFFFFFu
                                ? -1
                                : static_cast<int32_t>(plan.FirstUavRootDescriptor);

    const uint64_t handle = dev.next_root_sig_handle++;
    dev.root_signatures[handle] = std::move(entry);
    *out_root_sig_handle = handle;
    return 0;
}

// The host GPU handle of the first entry of a shader-visible heap, or false
// when the heap cannot be named by a shader at all.
static bool ResolveHeapGpuStart(const DescriptorHeapEntry& heap, uint64_t& out) {
#if defined(_WIN32)
    if (!heap.native) {
        return false;
    }
    if (heap.desc.ShaderVisible == 0u ||
        (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
         heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        return false;
    }
    out = heap.native->GetGPUDescriptorHandleForHeapStart().ptr;
    return true;
#else
    (void)heap;
    (void)out;
    return false;
#endif
}

// F9: releases the heap window a table binding pinned. The heap the binding
// named is looked up again, because a binding can outlive the heap it was made
// against and a release of a run nobody holds would move a live one.
static void ReleaseBindingWindow(D3D12XsDeviceState& dev, RootParameterBinding& binding) {
#if defined(_WIN32)
    if (!binding.window_pinned) return;
    binding.window_pinned = false;
    auto it = dev.descriptor_heaps.find(binding.heap_handle);
    if (it == dev.descriptor_heaps.end() || !it->second->mirror) return;
    DescriptorHeapEntry& heap = *it->second;
    heap.mirror->ReleaseWindow(binding.base_descriptor, binding.num_descriptors);
    // F44: the slots the released window named are no longer pinned, so the
    // mirror may hand them to another console slot. The clears it owes for the
    // host slots it recycled are written here, at the moment the table stops
    // naming them, instead of waiting for an unrelated descriptor write to
    // drain them: a recycled slot must not keep a view of a resource that may
    // already be gone.
    ID3D12Device* native_dev = NativeDeviceOf(dev);
    if (!heap.native || !native_dev) return;
    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap.native->GetCPUDescriptorHandleForHeapStart();
    const auto heap_type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap.desc.Type);
    for (const blackwall::gpu::DescriptorSlotClear& clear : heap.mirror->TakeSlotClears()) {
        D3D12_CPU_DESCRIPTOR_HANDLE target = start;
        target.ptr += static_cast<SIZE_T>(clear.host_slot) * heap.increment;
        // Issue #583: the clear is the typed null of the kind the slot held.
        WriteTypedNullHostDescriptorSlot(native_dev, heap_type, clear.kind, target);
    }
#else
    (void)dev;
    (void)binding;
#endif
}

int32_t D3D12XboxSetRootTable(uint64_t device_handle,
                              uint64_t root_sig_handle,
                              uint32_t root_param_index,
                              uint64_t heap_handle,
                              uint32_t base_descriptor,
                              uint32_t num_descriptors) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_TABLE) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    if (num_descriptors == 0u || num_descriptors != r.NumDescriptors) {
        // The register range the signature declares is fixed, so a window of a
        // different size is a different table and cannot use this parameter.
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (heap.desc.Type != r.HeapType || heap.desc.ShaderVisible == 0u) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    if (base_descriptor >= heap.desc.NumDescriptors ||
        num_descriptors > heap.desc.NumDescriptors - base_descriptor) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }
    uint64_t gpu_start = 0;
    if (!ResolveHeapGpuStart(heap, gpu_start)) {
        dev.root_binding_stats.TablesRefused += 1;
        return -1;
    }

    // F9: the window is the run a mirrored heap has to place and pin, so the
    // table names the host run the pool gave it and not its console index. A
    // window that cannot be placed - the pool has no free run, or a slot of it
    // is pinned by another table - is refused as a table, not drawn wrong.
    uint32_t host_base_descriptor = base_descriptor;
    if (heap.mirror) {
        RootParameterBinding& previous = rs.bindings[root_param_index];
        if (previous.bound) ReleaseBindingWindow(dev, previous);
        if (!heap.mirror->EnsureWindow(base_descriptor, num_descriptors, host_base_descriptor)) {
            dev.root_binding_stats.TablesRefused += 1;
            return -1;
        }
    }

    RootParameterBinding& b = rs.bindings[root_param_index];
    // Issue #772: a rebind replaces the metadata buffer the parameter carried,
    // so the old words never outlive the table they named.
#if defined(_WIN32)
    if (b.metadata_buffer) {
        b.metadata_buffer->Release();
        b.metadata_buffer = nullptr;
    }
#endif
    b.metadata_gpu_address = 0;
    b.bound = true;
    b.heap_handle = heap_handle;
    b.base_descriptor = base_descriptor;
    b.num_descriptors = num_descriptors;
    b.heap_generation = heap.write_generation;
    b.window_pinned = heap.mirror != nullptr;
    b.table_gpu_handle =
        gpu_start + static_cast<uint64_t>(host_base_descriptor) * heap.increment;
    dev.root_binding_stats.TablesBound += 1;

    // Issue #1226: decide whether this table binding is promoted to a root
    // descriptor. A one-register table with a host GPU address reaches the
    // promoted root bind its signature parameter was built for; a
    // multi-register table, a sampler or any refusal falls through unchanged to
    // the descriptor-table bind. With the switch off no plan is built and the
    // counters stay zero.
    const bool signature_promoted =
        root_param_index < rs.promoted_params.size() &&
        rs.promoted_params[root_param_index] != 0u;
    const uint64_t slot_address =
        base_descriptor < heap.slot_gpu_address.size()
            ? heap.slot_gpu_address[base_descriptor]
            : 0u;
    b.promoted = false;
    b.promoted_gpu_address = 0;
    if (blackwall::gpu::rootbinding::RootBindingPromotionEnabled()) {
        blackwall::gpu::rootbinding::PromotionOptions options;
        options.enabled = true;
        const blackwall::gpu::rootbinding::ReflectedBinding binding =
            ReflectedBindingForTable(r.RangeType, r.RegisterSpace, r.ShaderRegister,
                                     num_descriptors, 0u);
        const blackwall::gpu::rootbinding::PromotionPlan promotion =
            blackwall::gpu::rootbinding::PlanRootBindingPromotion(&binding, 1u, options);
        if (promotion.promoted.size() == 1u && signature_promoted && slot_address != 0u) {
            b.promoted = true;
            b.promoted_gpu_address = slot_address;
            dev.root_binding_stats.RootBindingsPromoted += 1;
        } else {
            dev.root_binding_stats.RootBindingsFallback += 1;
        }
    } else if (signature_promoted && slot_address != 0u) {
        // A signature built while the switch was on keeps its root-descriptor
        // parameter, so it still binds the promoted address without building a
        // plan or moving a counter.
        b.promoted = true;
        b.promoted_gpu_address = slot_address;
    }

    // Issue #772: publish the table's indirection metadata. The plan names the
    // root parameter the metadata buffer binds at, and the host parameter the
    // signature reserved for it has to be that same slot. With the switch off
    // no plan is asked, no buffer is made and no word is written.
    if (TableIndirectionMetadataArmed()) {
        const blackwall::gpu::d3d12x::TableIndirectionPlan metadata_plan =
            blackwall::gpu::d3d12x::PlanTableIndirection(
                num_descriptors, heap.increment,
                static_cast<std::uint32_t>(rs.remap.size()));
        bool metadata_ok =
            metadata_plan.ok && rs.table_indirection_param_idx >= 0 &&
            metadata_plan.root_parameter ==
                static_cast<std::uint32_t>(rs.table_indirection_param_idx);
#if defined(_WIN32)
        if (metadata_ok) {
            ID3D12Device* native_dev = NativeDeviceOf(dev);
            if (!native_dev) {
                metadata_ok = false;
            } else {
                const std::vector<std::uint32_t> words =
                    blackwall::gpu::d3d12x::EncodeTableIndirectionMetadata(metadata_plan);
                metadata_ok = !words.empty() &&
                              CreateTableMetadataUploadBuffer(native_dev, words,
                                                              &b.metadata_buffer,
                                                              &b.metadata_gpu_address);
            }
        }
#else
        metadata_ok = false;
#endif
        if (metadata_ok) {
            dev.root_binding_stats.TableMetadataBound += 1;
        } else {
            dev.root_binding_stats.TableMetadataRefused += 1;
        }
    }
    return 0;
}

int32_t D3D12XboxSetRootConstants(uint64_t device_handle,
                                  uint64_t root_sig_handle,
                                  uint32_t root_param_index,
                                  const uint32_t* values,
                                  uint32_t count,
                                  uint32_t dest_offset) {
    if (!values || count == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS) {
        return -1;
    }
    const uint32_t total = r.NumDescriptors;  // the parameter's 32-bit value count
    if (dest_offset >= total || count > total - dest_offset) {
        return -1;
    }
    RootParameterBinding& b = rs.bindings[root_param_index];
    b.constants.resize(total, 0u);
    for (uint32_t i = 0; i < count; ++i) {
        b.constants[dest_offset + i] = values[i];
    }
    b.bound = true;
    b.constants_set = (std::max)(b.constants_set, dest_offset + count);
    dev.root_binding_stats.ConstantsBound += 1;
    return 0;
}

int32_t D3D12XboxSetRootDescriptor(uint64_t device_handle,
                                   uint64_t root_sig_handle,
                                   uint32_t root_param_index,
                                   uint64_t gpu_address) {
    if (gpu_address == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto rs_it = dev.root_signatures.find(root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    if (r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_CBV &&
        r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_SRV &&
        r.Kind != D3D12XBOX_ROOT_PARAMETER_KIND_UAV) {
        return -1;
    }
    RootParameterBinding& b = rs.bindings[root_param_index];
    b.bound = true;
    b.gpu_address = gpu_address;
    dev.root_binding_stats.RootDescriptorsBound += 1;
    return 0;
}

// Publishes the recorded bindings on `cmd`, which is what the console does when
// its command list reaches a draw or a dispatch. A table whose heap moved since
// it was bound is resolved again here, so a stale window never reaches the
// driver. Returns how many parameters were published.
static uint32_t ApplyRootBindings(D3D12XsDeviceState& dev,
                                  RootSignatureEntry& rs,
                                  ID3D12GraphicsCommandList* cmd,
                                  bool compute) {
#if defined(_WIN32)
    if (!rs.bindless || !cmd) {
        return 0;
    }
    uint32_t published = 0u;
    // A shader-visible table is read out of the heap the command list has set,
    // not out of the handle alone, so the heaps the bound tables come from are
    // set here first. One heap of each kind is all the host accepts.
    {
        ID3D12DescriptorHeap* heaps[2] = {nullptr, nullptr};
        UINT heap_count = 0u;
        for (size_t i = 0; i < rs.remap.size(); ++i) {
            if (rs.remap[i].Kind != D3D12XBOX_ROOT_PARAMETER_KIND_TABLE ||
                !rs.bindings[i].bound) {
                continue;
            }
            auto heap_it = dev.descriptor_heaps.find(rs.bindings[i].heap_handle);
            if (heap_it == dev.descriptor_heaps.end() || !heap_it->second->native) {
                continue;
            }
            ID3D12DescriptorHeap* const native = heap_it->second->native;
            const uint32_t slot = heap_it->second->desc.Type ==
                                          D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                      ? 1u
                                      : 0u;
            if (heaps[slot] == nullptr) {
                heaps[slot] = native;
                heap_count += 1u;
            }
        }
        if (heap_count > 0u) {
            if (heaps[0] == nullptr) {
                heaps[0] = heaps[1];
            }
            cmd->SetDescriptorHeaps(heap_count, heaps);
        }
    }
    for (size_t i = 0; i < rs.remap.size(); ++i) {
        const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[i];
        RootParameterBinding& b = rs.bindings[i];
        if (!b.bound) {
            continue;
        }
        const UINT slot = static_cast<UINT>(r.HostSlot);
        switch (r.Kind) {
            case D3D12XBOX_ROOT_PARAMETER_KIND_CONSTANTS:
                if (b.constants_set == 0u || b.constants.empty()) {
                    continue;
                }
                if (compute) {
                    cmd->SetComputeRoot32BitConstants(slot, b.constants_set, b.constants.data(), 0);
                } else {
                    cmd->SetGraphicsRoot32BitConstants(slot, b.constants_set, b.constants.data(), 0);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_CBV:
                if (compute) {
                    cmd->SetComputeRootConstantBufferView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootConstantBufferView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_SRV:
                if (compute) {
                    cmd->SetComputeRootShaderResourceView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootShaderResourceView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_UAV:
                // F10: the same binding through the console's own root signature
                // description, which a title can build without the host's slots.
                NoteUavBindingAddress(b.gpu_address);
                if (compute) {
                    cmd->SetComputeRootUnorderedAccessView(slot, b.gpu_address);
                } else {
                    cmd->SetGraphicsRootUnorderedAccessView(slot, b.gpu_address);
                }
                break;
            case D3D12XBOX_ROOT_PARAMETER_KIND_TABLE: {
                // Issue #1226: a promoted one-register table is published as a
                // root descriptor at its own slot instead of a descriptor table.
                if (b.promoted && b.promoted_gpu_address != 0u) {
                    switch (r.RangeType) {
                        case D3D12XBOX_DESCRIPTOR_RANGE_CBV:
                            if (compute) {
                                cmd->SetComputeRootConstantBufferView(slot,
                                                                      b.promoted_gpu_address);
                            } else {
                                cmd->SetGraphicsRootConstantBufferView(slot,
                                                                       b.promoted_gpu_address);
                            }
                            break;
                        case D3D12XBOX_DESCRIPTOR_RANGE_SRV:
                            if (compute) {
                                cmd->SetComputeRootShaderResourceView(slot,
                                                                      b.promoted_gpu_address);
                            } else {
                                cmd->SetGraphicsRootShaderResourceView(slot,
                                                                       b.promoted_gpu_address);
                            }
                            break;
                        case D3D12XBOX_DESCRIPTOR_RANGE_UAV:
                            NoteUavBindingAddress(b.promoted_gpu_address);
                            if (compute) {
                                cmd->SetComputeRootUnorderedAccessView(slot,
                                                                       b.promoted_gpu_address);
                            } else {
                                cmd->SetGraphicsRootUnorderedAccessView(slot,
                                                                        b.promoted_gpu_address);
                            }
                            break;
                        default:
                            break;
                    }
                    break;
                }
                auto heap_it = dev.descriptor_heaps.find(b.heap_handle);
                if (heap_it == dev.descriptor_heaps.end() || !heap_it->second->native) {
                    continue;  // the heap is gone; there is no window to name
                }
                DescriptorHeapEntry& heap = *heap_it->second;
                if (b.heap_generation != heap.write_generation) {
                    uint64_t gpu_start = 0;
                    if (!ResolveHeapGpuStart(heap, gpu_start)) {
                        continue;
                    }
                    // F9: a mirrored window is wherever the pool placed it, so
                    // the run it is named by is read back rather than assumed
                    // to start at the console index.
                    uint32_t host_base_descriptor = b.base_descriptor;
                    if (heap.mirror) {
                        const uint32_t mapped = heap.mirror->HostSlot(b.base_descriptor);
                        if (mapped == blackwall::gpu::kInvalidDescriptorSlot) {
                            continue;  // the run is gone; the table cannot be named
                        }
                        host_base_descriptor = mapped;
                    }
                    b.table_gpu_handle =
                        gpu_start + static_cast<uint64_t>(host_base_descriptor) * heap.increment;
                    b.heap_generation = heap.write_generation;
                    b.stale_resyncs += 1u;
                    dev.root_binding_stats.TablesResynced += 1;
                }
                const D3D12_GPU_DESCRIPTOR_HANDLE h{b.table_gpu_handle};
                if (compute) {
                    cmd->SetComputeRootDescriptorTable(slot, h);
                } else {
                    cmd->SetGraphicsRootDescriptorTable(slot, h);
                }
                // Issue #772: the table's indirection metadata words, held in
                // the binding's upload buffer, at the root parameter the plan
                // named. A signature built with the switch off has no metadata
                // parameter and binds nothing here.
                if (rs.table_indirection_param_idx >= 0 && b.metadata_gpu_address != 0) {
                    const UINT metadata_slot =
                        static_cast<UINT>(rs.table_indirection_param_idx);
                    if (compute) {
                        cmd->SetComputeRootShaderResourceView(metadata_slot,
                                                              b.metadata_gpu_address);
                    } else {
                        cmd->SetGraphicsRootShaderResourceView(metadata_slot,
                                                               b.metadata_gpu_address);
                    }
                }
                break;
            }
            default:
                continue;
        }
        b.applied_count += 1u;
        published += 1u;
    }
    if (compute) {
        dev.root_binding_stats.DispatchesApplied += 1;
    } else {
        dev.root_binding_stats.DrawsApplied += 1;
    }
    return published;
#else
    (void)dev;
    (void)rs;
    (void)cmd;
    (void)compute;
    return 0;
#endif
}

int32_t D3D12XboxGetRootBindingInfo(uint64_t device_handle,
                                    uint64_t root_sig_handle,
                                    uint32_t root_param_index,
                                    D3D12XBOX_ROOT_BINDING_INFO* out_info) {
    if (!out_info) {
        return -1;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto rs_it = dev_it->second->root_signatures.find(root_sig_handle);
    if (rs_it == dev_it->second->root_signatures.end()) {
        return -2;
    }
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.bindless || root_param_index >= rs.remap.size()) {
        return -1;
    }
    const D3D12XBOX_ROOT_PARAMETER_REMAP& r = rs.remap[root_param_index];
    const RootParameterBinding& b = rs.bindings[root_param_index];
    out_info->Kind = r.Kind;
    out_info->Bound = b.bound ? 1u : 0u;
    out_info->AppliedCount = b.applied_count;
    out_info->StaleResyncs = b.stale_resyncs;
    out_info->HeapHandle = b.heap_handle;
    out_info->BaseDescriptor = b.base_descriptor;
    out_info->NumDescriptors = b.num_descriptors;
    out_info->TableGpuHandle = b.table_gpu_handle;
    out_info->GpuAddress = b.gpu_address;
    out_info->Num32BitValues = b.constants_set;
    return 0;
}

int32_t D3D12XboxGetRootBindingStats(uint64_t device_handle,
                                     D3D12XBOX_ROOT_BINDING_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    *out_stats = it->second->root_binding_stats;
    // The guest command-list counters are process wide (see their comment by
    // the pending-table record), so they are read from there rather than from
    // the device state.
    out_stats->GuestTablesRepublished =
        g_guest_tables_republished.load(std::memory_order_relaxed);
    out_stats->GuestTablesDropped = g_guest_tables_dropped.load(std::memory_order_relaxed);
    return 0;
}

int32_t D3D12XboxGetBindlessRootSignatureObject(uint64_t device_handle,
                                               uint64_t root_sig_handle,
                                               void** out_root_signature) {
    if (!out_root_signature) {
        return -1;
    }
    *out_root_signature = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto rs_it = dev_it->second->root_signatures.find(root_sig_handle);
    if (rs_it == dev_it->second->root_signatures.end()) {
        return -2;
    }
#if defined(_WIN32)
    RootSignatureEntry& rs = *rs_it->second;
    if (!rs.native) {
        return -3;
    }
    // The object stands for the host signature the console one was remapped
    // into, and carries the two handles it came from. A guest list that is
    // given it publishes what was recorded on the signature at its next draw or
    // dispatch, which is the only way the console binding model reaches a guest
    // command list.
    auto* proxy = new XboxD3D12SimpleObjectProxy();
    proxy->lpVtbl = kXboxSimpleObjProxyVtbl.data();
    rs.native->AddRef();
    proxy->pc_obj = rs.native;
    proxy->kind = "RootSignature";
    proxy->root_sig_uses_table = rs.uses_descriptor_table;
    proxy->bindless_device_handle = device_handle;
    proxy->bindless_root_sig_handle = root_sig_handle;
    *out_root_signature = proxy;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxCreateGuestDevice(uint64_t device_handle, void** out_guest_device) {
    if (!out_guest_device) {
        return -1;
    }
    *out_guest_device = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
#if defined(_WIN32)
    if (!it->second->backend) {
        return -3;
    }
    auto* native = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    if (!native) {
        return -3;
    }
    // A title-facing device proxy over the handle-based device's own host
    // device, so a harness drives the COM command-list path a real title calls
    // against the same device the handle APIs describe.
    auto* proxy = new XboxD3D12DeviceProxy();
    proxy->lpVtbl = kXboxDeviceProxyVtbl.data();
    proxy->sdk_version = 0x20004u;
    native->AddRef();
    proxy->pc_device = native;
    proxy->pc_adapter = nullptr;
    AcquireVramSlabSpareHeapProbe();
    proxy->holds_vram_slab_spare_probe = true;
    // Stage F78: the per-queue timestamp profiler holds one query heap per
    // host device; this is where the handle path's device joins it.
    blackwall::gpu::passes::GpuPassProfiler::Global().AttachDevice(native, native);
    // F22: the COM creation path answers from the pipeline library this handle
    // device carries, so the proxy remembers which device it was opened from.
    proxy->owner_device_handle = device_handle;
    proxy->book_host_identity = ShimBackendBookHostIdentity(it->second->backend.get());
    // Issue #576: the guest COM device proxy has its own lift cache, so the
    // recorded book is preloaded into it as well when the switch arms it.
    ResolveShimPipelineWarmup();
    if (ShimPipelineWarmupArmed()) {
        const std::shared_ptr<blackwall::rdna2::LiftCache> lift_cache =
            proxy->LiftCacheRef();
        proxy->preload_host_counts = std::make_shared<ShimPreloadHostCounts>();
        proxy->preload_run = StartShimPipelinePreload(
            *lift_cache, proxy->book_host_identity,
            ShimPreloadHostBuildForProxy(*proxy, ShimPipelineBookDirectory()));
    }
    *out_guest_device = proxy;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxCreateNullHostGuestDevice(void** out_guest_device) {
    if (!out_guest_device) {
        return -1;
    }
    *out_guest_device = nullptr;
#if defined(_WIN32)
    // Issue #846: a title-facing device proxy that carries no host adapter, so a
    // harness can drive the null-device command-allocator fallback. Only the
    // proxy object and its vtable are set up; no host device exists behind it.
    auto* proxy = new XboxD3D12DeviceProxy();
    proxy->lpVtbl = kXboxDeviceProxyVtbl.data();
    proxy->sdk_version = 0x20004u;
    proxy->pc_device = nullptr;
    proxy->pc_adapter = nullptr;
    proxy->owner_device_handle = 0;
    *out_guest_device = proxy;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxGetGuestDescriptorHeapMirrorStats(
    void* guest_heap,
    D3D12XBOX_DESCRIPTOR_MIRROR_STATS* out_stats) {
    if (!guest_heap || !out_stats) {
        return -1;
    }
    *out_stats = D3D12XBOX_DESCRIPTOR_MIRROR_STATS{};
    // The pointer is only read as the shim's own heap proxy once its marker says
    // that is what it is.
    const auto* candidate = static_cast<const XboxD3D12DescriptorHeapProxy*>(guest_heap);
    if (candidate->magic != kDescHeapProxyMagic) {
        return -1;
    }
#if defined(_WIN32)
    auto* heap = const_cast<XboxD3D12DescriptorHeapProxy*>(
        static_cast<const XboxD3D12DescriptorHeapProxy*>(guest_heap));
    out_stats->ConsoleSlots = heap->orig_desc.NumDescriptors;
    // Issue #531 and #583: a mirrored heap's host slots are the mirror's pool
    // (limit - the reserved typed null bank), not the host heap's count, which
    // also carries the bank.
    out_stats->HostSlots = heap->mirror ? heap->mirror->host_slots() : heap->host_descriptors;
    if (!heap->mirror) {
        return 0;
    }
    out_stats->Mirrored = 1;
    const blackwall::gpu::DescriptorMirrorStats counters = heap->mirror->Stats();
    out_stats->Writes = counters.writes;
    out_stats->Marks = counters.marks;
    out_stats->Evictions = counters.evictions;
    out_stats->PoolExhaustions = counters.pool_exhaustions;
    out_stats->Clears = counters.clears;
    out_stats->WindowsPinned = counters.windows_pinned;
    out_stats->WindowsRefused = counters.windows_refused;
    out_stats->PeakHostSlots = counters.peak_host_slots;
    out_stats->HostSlotsInUse = counters.host_slots_in_use;
    out_stats->ResourcesRetained = counters.resources_retained;
    out_stats->ResourcesReleased = counters.resources_released;
    out_stats->SlotsRetired = counters.slots_retired;
    out_stats->DelayedRecycles = counters.delayed_recycles;
    out_stats->KindUpdates = counters.kind_updates;
    out_stats->KindClears = counters.kind_clears;
    out_stats->SyncedSlots = counters.synced_slots;
    out_stats->RefusedDoubleSync = counters.refused_double_sync;
    out_stats->StaleMarks = counters.stale_marks;
    out_stats->GpuHandlesTranslated = counters.gpu_handles_translated;
    out_stats->GpuHandlesUntranslated = counters.gpu_handles_untranslated;
    out_stats->ReleasedDrained = counters.released_drained;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxGetGuestDescriptorRange(void* guest_heap,
                                         D3D12XBOX_DESCRIPTOR_RANGE* out_range) {
    if (!guest_heap || !out_range) {
        return -1;
    }
    *out_range = D3D12XBOX_DESCRIPTOR_RANGE{};
    // The pointer is only read as the shim's own heap proxy once its marker says
    // that is what it is.
    const auto* candidate = static_cast<const XboxD3D12DescriptorHeapProxy*>(guest_heap);
    if (candidate->magic != kDescHeapProxyMagic) {
        return -1;
    }
#if defined(_WIN32)
    auto* heap = const_cast<XboxD3D12DescriptorHeapProxy*>(candidate);
    uint64_t begin = 0;
    uint64_t end = 0;
    if (!GuestDescriptorRange(*heap, begin, end)) {
        return -2;
    }
    out_range->First = begin;
    out_range->End = end;
    out_range->Increment = heap->increment;
    return 0;
#else
    return -3;
#endif
}

int32_t D3D12XboxIsKnownDescriptorHandle(uint64_t handle) {
#if defined(_WIN32)
    D3D12_CPU_DESCRIPTOR_HANDLE h{};
    h.ptr = static_cast<SIZE_T>(handle);
    return IsKnownDescriptorHandle(h) ? 1 : 0;
#else
    (void)handle;
    return -1;
#endif
}

// Issue #1103: the refused-handle counter the [STATS] line carries as
// deschandle_refused=, cumulative since process start.
uint64_t D3D12XboxGetDescriptorHandleRefusalCount(void) {
    return g_descriptor_handle_refused.load(std::memory_order_relaxed);
}

// Issue #1194: the device-free seam the resource-creation removal latch test
// drives. It runs the same latch helper the creation paths call with the call
// name, failure code and removal reason a host device would have answered, so
// the latch, the log line and the counters are exercised with no device.
int32_t D3D12XboxNoteResourceCreateFailure(const char* call_name, int32_t call_hresult,
                                           int32_t removal_reason) {
#if defined(_WIN32)
    NoteResourceCreateFailureWithReason(nullptr, nullptr, call_name,
                                        static_cast<HRESULT>(call_hresult),
                                        static_cast<HRESULT>(removal_reason));
    return 0;
#else
    (void)call_name; (void)call_hresult; (void)removal_reason;
    return -1;
#endif
}

// Issue #1194: the failed resource-creation counters the [STATS] line carries as
// res_create_failures= and res_create_removals=, cumulative since process start.
uint64_t D3D12XboxGetResourceCreateFailureCount(void) {
#if defined(_WIN32)
    return g_resource_create_failures.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

uint64_t D3D12XboxGetResourceCreateRemovalCount(void) {
#if defined(_WIN32)
    return g_resource_create_removals.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

int32_t D3D12XboxCreateDescriptorHeap(uint64_t device_handle,
    const D3D12XBOX_DESCRIPTOR_HEAP_DESC* desc,
    uint64_t* out_heap_handle) {
    if (!desc || desc->NumDescriptors == 0 || !out_heap_handle) {
        return -1;
    }
    *out_heap_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto entry = std::make_unique<DescriptorHeapEntry>();
    entry->desc = *desc;

#if defined(_WIN32)
    if (!dev.use_vulkan && dev.backend) {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev) {
            return -3;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hdesc{};
        hdesc.Type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(desc->Type);
        // F9: a console heap above the host's own limit is made at the limit and
        // served through a mirror, so the host is never asked for a heap it
        // cannot make and the console's slot count stays what the title asked.
        // Issue #531: the limit is a ceiling on every shader-visible view or
        // sampler heap, mirrored whether or not the switch is armed. F65 adds
        // the adapter ceiling on the same decision, which is the plan both heap
        // paths share.
        const bool view_or_sampler =
            desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
            desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        const blackwall::gpu::ConsoleDescriptorHeapPlan heap_plan =
            blackwall::gpu::PlanConsoleDescriptorHeap(
                desc->NumDescriptors, desc->ShaderVisible != 0, view_or_sampler,
                DescriptorMirrorArmed(), ShimHostDescriptorLimit(), ShimDescriptorHeapCeiling());
        const bool mirrored = heap_plan.mirrored;
        const uint32_t host_descriptors = heap_plan.host_descriptors;
        hdesc.NumDescriptors = host_descriptors;
        hdesc.Flags = (desc->ShaderVisible &&
                       (desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                        desc->Type == D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER))
                          ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                          : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hdesc.NodeMask = 0;
        HRESULT hr = native_dev->CreateDescriptorHeap(
            &hdesc, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&entry->native));
        if (FAILED(hr) || !entry->native) {
            return static_cast<int32_t>(hr);
        }
        // The stride between two descriptors is the host's, never the console's:
        // the console's own heap carries no descriptor size. It is read here,
        // while the device is held anyway, so that a console-layout write into
        // the heap needs no second lookup and no second lock.
        const auto inc_type = desc->Type <= 3u
                                  ? static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(desc->Type)
                                  : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        entry->increment = native_dev->GetDescriptorHandleIncrementSize(inc_type);
        if (mirrored) {
            // Issue #531 and #583: the typed null bank at the top of the host
            // heap, written once and kept out of the mirror's pool, exactly as
            // the COM heap path above reserves it.
            WriteNullDescriptorBank(native_dev, hdesc.Type,
                                    entry->native->GetCPUDescriptorHandleForHeapStart(),
                                    entry->increment, heap_plan.host_descriptors);
            entry->mirror = std::make_unique<blackwall::gpu::DescriptorMirror>(
                desc->NumDescriptors, heap_plan.pool_slots);
        }
    }
#endif
    if (entry->increment == 0) {
        // 32 is what the host reports for a 64-bit build; a heap on the
        // Vulkan backend has no host descriptor stride at all yet.
        entry->increment = 32;
    }

    entry->slot_gpu_address.assign(desc->NumDescriptors, 0u);
    const uint64_t handle = dev.next_heap_handle++;
    dev.descriptor_heaps[handle] = std::move(entry);
    *out_heap_handle = handle;
    return 0;
}

int32_t D3D12XboxDestroyDescriptorHeap(uint64_t device_handle, uint64_t heap_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    return it->second->descriptor_heaps.erase(heap_handle) > 0 ? 0 : -2;
}

uint32_t D3D12XboxGetDescriptorHandleIncrementSize(uint64_t device_handle, uint32_t heap_type) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return 0;
    }
#if defined(_WIN32)
    auto* native_dev = static_cast<ID3D12Device*>(it->second->backend->NativeDevice());
    if (native_dev) {
        return native_dev->GetDescriptorHandleIncrementSize(
            static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap_type));
    }
#endif
    (void)heap_type;
    return 32;
}

// ---------------------------------------------------------------------------
// Console-layout descriptors and samplers
// ---------------------------------------------------------------------------
//
// A title writes descriptors of its own 32- or 64-byte layout into a heap
// rather than through the host's view descriptions. Everything below is where
// that layout is read: the bytes are decoded, held to the host's view limits,
// and written to the host heap at the index the title names. A descriptor the
// host cannot take is refused here, with the failing field, rather than
// handed to the driver.

// The console writes a descriptor in a 32- or a 64-byte slot and in no other
// size, so a size that is neither is not a descriptor this runner can read.
static bool IsConsoleDescriptorSize(uint64_t bytes) {
    return bytes == 32 || bytes == 64;
}

// Whether the console's dimension is a raw buffer view, which the host spells
// with an element stride of zero and an element type of R32_TYPELESS. The
// console's buffer, structured-buffer and raw-buffer dimensions are all a
// buffer view on the host; the element stride and the format are what tell
// them apart.
static bool IsRawBufferDimension(uint32_t view_dimension) {
    return view_dimension == D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER;
}

int32_t D3D12XboxInspectConsoleDescriptor(
    const void* raw_descriptor,
    uint64_t raw_bytes,
    D3D12XBOX_CONSOLE_DESCRIPTOR_INFO* out_info) {
    if (!raw_descriptor || !out_info || !IsConsoleDescriptorSize(raw_bytes)) {
        return -1;
    }
    blackwall::gpu::ConsoleDescriptor decoded{};
    const auto st = blackwall::gpu::DecodeConsoleDescriptor(
        raw_descriptor, static_cast<size_t>(raw_bytes), decoded);
    if (!st.ok()) {
        return -1;
    }
    out_info->Kind = static_cast<uint32_t>(decoded.kind);
    out_info->WordCount = decoded.word_count;
    out_info->Address = decoded.address;
    out_info->SizeInBytes = decoded.size;
    out_info->Format = decoded.format;
    out_info->Flags = decoded.flags;
    return 0;
}

int32_t D3D12XboxInspectConsoleSampler(
    const uint32_t words[27],
    int32_t aniso_point_mip,
    D3D12XBOX_CONSOLE_SAMPLER_INFO* out_info) {
    if (!words || !out_info) {
        return -1;
    }
    blackwall::gpu::HostSamplerDesc decoded{};
    const auto st = blackwall::gpu::DecodeConsoleSampler(words, aniso_point_mip != 0, decoded);
    if (!st.ok()) {
        return -1;
    }
    out_info->Filter = decoded.filter;
    out_info->AddressU = decoded.address_u;
    out_info->AddressV = decoded.address_v;
    out_info->AddressW = decoded.address_w;
    out_info->MipLodBias = decoded.mip_lod_bias;
    out_info->MaxAnisotropy = decoded.max_anisotropy;
    out_info->ComparisonFunc = decoded.comparison_func;
    for (uint32_t i = 0; i < 4u; ++i) {
        out_info->BorderColor[i] = decoded.border_color[i];
    }
    out_info->MinLod = decoded.min_lod;
    out_info->MaxLod = decoded.max_lod;
    return 0;
}

int32_t D3D12XboxGetConsoleSamplerSlotStats(D3D12XBOX_CONSOLE_SAMPLER_SLOT_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    const blackwall::gpu::ConsoleSamplerSlotCounters counters =
        blackwall::gpu::GetConsoleSamplerSlotCounters();
    out_stats->Decoded = counters.decoded;
    out_stats->Fallback = counters.fallback;
    return 0;
}

// What a console view write needs from the caller: the host format resolved
// for the resource the descriptor names (0 for a typeless buffer view), the
// dimension of the view, the structure stride of a structured buffer view, and
// how many bytes the resource can hold (0 when the caller does not know).
struct ConsoleViewInputs {
    uint32_t dxgi_format = 0;
    uint32_t view_dimension = 0;
    uint32_t element_stride = 0;
    uint64_t resource_size_in_bytes = 0;
};

// The host view a decoded console descriptor becomes. A sampler is not a view,
// so it has no plan here at all.
struct ConsoleViewPlan {
    blackwall::gpu::HostBufferView buffer{};
    blackwall::gpu::HostConstantBufferView cbv{};
};

// Holds a decoded console descriptor to the host's own rules: the element
// arithmetic of a buffer view and the placement limits of a constant buffer
// view are decisions over plain values (`coherence.cpp`), so a whole table of
// descriptors can be checked here before any of it reaches a heap.
static bool PlanConsoleView(const blackwall::gpu::ConsoleDescriptor& decoded,
                            const ConsoleViewInputs& in,
                            ConsoleViewPlan& out) {
    switch (decoded.kind) {
        case blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer:
            return blackwall::gpu::TranslateConsoleConstantBufferView(
                       decoded, in.resource_size_in_bytes, out.cbv)
                .ok();
        case blackwall::gpu::ConsoleDescriptorKind::kShaderResource:
        case blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess:
            return blackwall::gpu::TranslateConsoleBufferView(decoded, in.element_stride, out.buffer)
                .ok();
        default:
            return false;
    }
}

// The resource that owns `address`, and how many bytes from its start the
// address is. A descriptor names an address, so this is what turns one into the
// resource the host needs to build a view; a range the runner does not know is
// not one the host can build a view from.
static bool LookupResourceRange(D3D12XsDeviceState& dev,
                                uint64_t address,
                                void*& out_resource,
                                uint64_t& out_offset) {
    for (const auto& range : dev.resource_ranges) {
        if (range.resource == nullptr || range.size == 0) {
            continue;
        }
        if (address < range.gpu_address) {
            continue;
        }
        const uint64_t offset = address - range.gpu_address;
        if (offset >= range.size) {
            continue;
        }
        out_resource = range.resource;
        out_offset = offset;
        return true;
    }
    return false;
}

#if defined(_WIN32)
// F9 and #583: the host slots the mirror recycled, cleared before anything new
// is written into them. A recycled descriptor must not keep a view of a
// resource that may already be gone, so it is replaced with the typed null of
// the kind the slot held, carried in the clear the mirror reported (the side
// table entry itself was already cleared at the recycle). The slot the caller
// is about to write is skipped, because the write that follows replaces it
// whole.
static void ClearRecycledDescriptorSlots(ID3D12Device* native_dev,
                                         DescriptorHeapEntry& heap,
                                         uint32_t except_slot) {
    if (!heap.mirror || !heap.native || !native_dev) return;
    const std::vector<blackwall::gpu::DescriptorSlotClear> clears =
        heap.mirror->TakeSlotClears();
    if (clears.empty()) return;
    const D3D12_CPU_DESCRIPTOR_HANDLE start = heap.native->GetCPUDescriptorHandleForHeapStart();
    const auto heap_type = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap.desc.Type);
    for (const blackwall::gpu::DescriptorSlotClear& clear : clears) {
        if (clear.host_slot == except_slot) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = start;
        handle.ptr += static_cast<SIZE_T>(clear.host_slot) * heap.increment;
        WriteTypedNullHostDescriptorSlot(native_dev, heap_type, clear.kind, handle);
    }
}
#endif

// Writes one console view into `heap` at `entry`. `inputs` and `plan` are what
// the caller already held the descriptor to (PlanConsoleView), so a value the
// host would refuse cannot reach it from here. `resource` is the host resource
// the descriptor's address resolves to, and `resource_offset` is how far into it
// the descriptor starts; a view of a buffer is placed by that offset, which is
// what makes a table entry read the bytes it names. A successful write moves the
// heap's generation, which is what a root table binding watches.
static int32_t WritePlannedConsoleView(D3D12XsDeviceState& dev,
                                       DescriptorHeapEntry& heap,
                                       uint32_t entry,
                                       const blackwall::gpu::ConsoleDescriptor& decoded,
                                       const ConsoleViewInputs& inputs,
                                       const ConsoleViewPlan& plan,
                                       void* resource = nullptr,
                                       uint64_t resource_offset = 0) {
#if defined(_WIN32)
    if (dev.use_vulkan || !heap.native) {
        // The Vulkan backend has no D3D12 view to write; its descriptor path is
        // a later stage, and a silent success here would hide that.
        return -3;
    }
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    // F9: a mirrored heap places the console slot wherever the pool has room
    // for it, so the slot the view is written at is the mirror's answer and not
    // the console index. A heap without a mirror keeps the direct index.
    uint32_t host_entry = entry;
    if (heap.mirror) {
        const auto target = heap.mirror->BeginWrite(entry);
        if (target.host_slot == blackwall::gpu::kInvalidDescriptorSlot) {
            // The pool had no unpinned slot to recycle: the write is refused
            // rather than written over a window a binding still names.
            return -4;
        }
        host_entry = target.host_slot;
        // Whatever the pool recycled is cleared before this slot is written, so
        // no recycled descriptor keeps a view of a resource that may be gone.
        ClearRecycledDescriptorSlots(native_dev, heap, host_entry);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap.native->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(host_entry) * heap.increment;
    auto* const view_resource = static_cast<ID3D12Resource*>(resource);
    // Issue #1226: the host GPU address this slot names, so a one-register
    // table binding can promote it to a root descriptor.
    uint64_t slot_address = 0;

    switch (decoded.kind) {
        case blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer: {
            D3D12_CONSTANT_BUFFER_VIEW_DESC d{};
            // A console constant buffer view names a console address, which is
            // not a host GPU address. When the address falls inside a host
            // resource registered through D3D12XboxRegisterResourceRange the
            // view is placed on that resource's own GPU address, clamped to the
            // bytes the resource has left there. An address no host resource
            // backs becomes the canonical null CBV, the same view the COM
            // CreateConstantBufferView path serves (I295); the debug layer
            // fails the process on a CBV naming an unmapped GPU address.
            void* cbv_resource = nullptr;
            uint64_t cbv_offset = 0;
            if (LookupResourceRange(dev, decoded.address, cbv_resource, cbv_offset) &&
                cbv_resource != nullptr) {
                auto* host_buffer = static_cast<ID3D12Resource*>(cbv_resource);
                const D3D12_RESOURCE_DESC host_desc = host_buffer->GetDesc();
                const uint64_t host_va = host_buffer->GetGPUVirtualAddress();
                if (host_va != 0 && host_desc.Width > cbv_offset) {
                    uint64_t size = plan.cbv.size_in_bytes;
                    const uint64_t remaining = host_desc.Width - cbv_offset;
                    if (size > remaining) size = remaining;
                    size -= size % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
                    const uint64_t location = host_va + cbv_offset;
                    if (size >= D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT &&
                        location % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0u) {
                        d.BufferLocation = location;
                        d.SizeInBytes = static_cast<uint32_t>(size);
                        slot_address = location;
                    }
                }
            }
            native_dev->CreateConstantBufferView(&d, handle);
            break;
        }
        case blackwall::gpu::ConsoleDescriptorKind::kShaderResource: {
            // F27: the range in bytes, which is what decides whether the host has
            // a form for this view at all. `PlanConsoleBufferSrv` answers the
            // byte-offset dimension on an adapter that creates one, the element
            // form on an adapter that does not, and a sanitized null SRV for a
            // range with no host form - the >4 GiB view whose element form would
            // remove the device.
            const DXGI_FORMAT format = IsRawBufferDimension(inputs.view_dimension)
                                           ? DXGI_FORMAT_R32_TYPELESS
                                           : static_cast<DXGI_FORMAT>(inputs.dxgi_format);
            const bool byte_offset_views =
                DeviceCreatesByteOffsetViews(dev.byte_offset_views, native_dev);
            blackwall::gpu::HostBufferSrvPlan srv{};
            if (!blackwall::gpu::PlanConsoleBufferSrv(
                     decoded, inputs.element_stride, plan.buffer.first_element,
                     resource != nullptr ? resource_offset : 0u, byte_offset_views, srv)
                     .ok()) {
                return -1;
            }
            if (srv.sanitized) {
                // The frame reads zeros where the range is, rather than the run
                // losing the device to a view no adapter form can state.
                WriteNullBufferSrv(native_dev, static_cast<uint32_t>(format),
                                   srv.structure_stride, handle);
                break;
            }
            if (srv.byte_offset_views &&
                TryCreateByteOffsetBufferSrv(native_dev, view_resource, srv,
                                             static_cast<uint32_t>(format), handle)) {
                break;
            }
            // The element form, which is also the fallback for a device whose
            // `ID3D12Device15` refused the byte-offset view.
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = format;
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.FirstElement = srv.first_element;
            d.Buffer.NumElements = srv.num_elements;
            d.Buffer.StructureByteStride = srv.structure_stride;
            native_dev->CreateShaderResourceView(view_resource, &d, handle);
            slot_address = view_resource != nullptr ? view_resource->GetGPUVirtualAddress() +
                                                          resource_offset
                                                    : 0u;
            break;
        }
        case blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess: {
            const uint32_t element_bytes =
                plan.buffer.structure_stride != 0u ? plan.buffer.structure_stride : 4u;
            const uint64_t shift = resource != nullptr ? resource_offset / element_bytes : 0u;
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = IsRawBufferDimension(inputs.view_dimension)
                           ? DXGI_FORMAT_R32_TYPELESS
                           : static_cast<DXGI_FORMAT>(inputs.dxgi_format);
            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            d.Buffer.FirstElement = plan.buffer.first_element + static_cast<uint32_t>(shift);
            d.Buffer.NumElements = plan.buffer.num_elements;
            d.Buffer.StructureByteStride = plan.buffer.structure_stride;
            d.Buffer.CounterOffsetInBytes = 0;
            // Issue #583: a raw UAV (R32_TYPELESS) is only legal with the raw
            // flag set; the runtime removes the device for one without it.
            if (IsRawBufferDimension(inputs.view_dimension)) {
                d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            }
            native_dev->CreateUnorderedAccessView(view_resource, nullptr, &d, handle);
            slot_address = view_resource != nullptr ? view_resource->GetGPUVirtualAddress() +
                                                          resource_offset
                                                    : 0u;
            break;
        }
        default:
            return -1;
    }
    if (entry < heap.slot_gpu_address.size()) {
        heap.slot_gpu_address[entry] = slot_address;
    }
    if (heap.mirror) {
        heap.mirror->CommitWrite(entry);
        // F56: record the resource and null kind for retention and typed clearing.
        // Issue #583: record the slot's kind in the side table first, so a
        // clear or a computed-index read selects the right typed null view.
        uint64_t resource_token = blackwall::gpu::kNoKeptDescriptorResource;
        blackwall::gpu::DescriptorSlotKind slot_kind = blackwall::gpu::DescriptorSlotKind::Unknown;
        switch (decoded.kind) {
            case blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer:
                slot_kind = blackwall::gpu::DescriptorSlotKind::ConstantBuffer;
                break;
            case blackwall::gpu::ConsoleDescriptorKind::kShaderResource:
                slot_kind = blackwall::gpu::DescriptorSlotKind::ShaderResource;
                break;
            case blackwall::gpu::ConsoleDescriptorKind::kUnorderedAccess:
                resource_token = resource ? reinterpret_cast<uint64_t>(resource)
                                          : blackwall::gpu::kNoKeptDescriptorResource;
                slot_kind = UavSlotKindOfFormat(inputs.dxgi_format, inputs.element_stride,
                                                inputs.view_dimension);
                break;
            default:
                break;
        }
        heap.mirror->NoteSlotKind(entry, slot_kind);
        heap.mirror->NoteBinding(entry, resource_token,
                                 blackwall::gpu::DescriptorUavKindOfSlotKind(slot_kind));
    }
    heap.write_generation += 1;
    return 0;
#else
    (void)dev;
    (void)heap;
    (void)entry;
    (void)decoded;
    (void)inputs;
    (void)plan;
    (void)resource;
    (void)resource_offset;
    return -3;  // no host view to write without D3D12
#endif
}

int32_t D3D12XboxWriteConsoleDescriptor(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const void* raw_descriptor,
    uint64_t raw_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes) {
    if (!raw_descriptor || !IsConsoleDescriptorSize(raw_bytes)) {
        return -1;
    }
    if (view_dimension > D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER) {
        return -1;
    }
    blackwall::gpu::ConsoleDescriptor decoded{};
    if (!blackwall::gpu::DecodeConsoleDescriptor(
              raw_descriptor, static_cast<size_t>(raw_bytes), decoded)
             .ok()) {
        return -1;
    }
    if (decoded.kind == blackwall::gpu::ConsoleDescriptorKind::kSampler) {
        // A sampler is not a view; the caller wants
        // D3D12XboxWriteConsoleSampler for it.
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (descriptor_index >= heap.desc.NumDescriptors) {
        return -1;  // the index is past the heap the title made
    }
    // A sampler heap holds samplers and a view heap holds views: a write that
    // crosses them is the title's bug, and the host would corrupt the heap.
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return -1;
    }

    const ConsoleViewInputs inputs{dxgi_format, view_dimension, element_stride,
                                  resource_size_in_bytes};
    ConsoleViewPlan plan{};
    if (!PlanConsoleView(decoded, inputs, plan)) {
        return -1;
    }
    return WritePlannedConsoleView(dev, heap, descriptor_index, decoded, inputs, plan);
}

int32_t D3D12XboxRegisterResourceRange(uint64_t device_handle,
                                       void* resource,
                                       uint64_t gpu_address,
                                       uint64_t size_in_bytes) {
    if (!resource || gpu_address == 0u || size_in_bytes == 0u) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& ranges = it->second->resource_ranges;
    for (auto& range : ranges) {
        if (range.resource == resource) {
            range.gpu_address = gpu_address;
            range.size = size_in_bytes;
            return 0;
        }
    }
    ranges.push_back(D3D12XsDeviceState::ResourceRange{gpu_address, size_in_bytes, resource});
    return 0;
}

int32_t D3D12XboxUnregisterResourceRange(uint64_t device_handle, void* resource) {
    if (!resource) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& ranges = it->second->resource_ranges;
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (ranges[i].resource == resource) {
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(i));
            return 0;
        }
    }
    return -2;
}

int32_t D3D12XboxStageConsoleDescriptorTable(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t base_descriptor,
    const void* raw,
    uint64_t raw_bytes,
    uint32_t descriptor_bytes,
    uint32_t dxgi_format,
    uint32_t view_dimension,
    uint32_t element_stride,
    uint64_t resource_size_in_bytes,
    uint32_t* out_staged) {
    if (!raw || !out_staged || !IsConsoleDescriptorSize(descriptor_bytes) ||
        raw_bytes < descriptor_bytes) {
        return -1;
    }
    if (view_dimension > D3D12XBOX_CONSOLE_VIEW_RAW_BUFFER) {
        return -1;
    }
    // Every entry of the table shares the heap's slot size, so a byte count that
    // is not a whole number of descriptors is a table the title did not finish
    // writing and is refused rather than truncated.
    if (raw_bytes % descriptor_bytes != 0) {
        return -1;
    }
    const uint64_t count64 = raw_bytes / descriptor_bytes;
    if (count64 == 0 || count64 > 0xFFFFFFFFull) {
        return -1;
    }
    const uint32_t count = static_cast<uint32_t>(count64);

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return -1;
    }
    if (base_descriptor >= heap.desc.NumDescriptors ||
        count > heap.desc.NumDescriptors - base_descriptor) {
        return -1;  // the table does not fit the heap it names
    }

    const ConsoleViewInputs inputs{dxgi_format, view_dimension, element_stride,
                                  resource_size_in_bytes};
    // First pass: decode and hold every entry to the host's rules. A table that
    // contains one descriptor the host cannot take writes none of them, so a
    // half-staged window is never left behind a heap.
    std::vector<blackwall::gpu::ConsoleDescriptor> decoded(count);
    std::vector<ConsoleViewPlan> plans(count);
    std::vector<void*> resources(count, nullptr);
    std::vector<uint64_t> offsets(count, 0);
    const auto* base = static_cast<const uint8_t*>(raw);
    for (uint32_t i = 0; i < count; ++i) {
        if (!blackwall::gpu::DecodeConsoleDescriptor(
                 base + static_cast<size_t>(i) * descriptor_bytes,
                 static_cast<size_t>(descriptor_bytes), decoded[i])
                 .ok()) {
            return -1;
        }
        if (!PlanConsoleView(decoded[i], inputs, plans[i])) {
            return -1;
        }
        if (decoded[i].kind == blackwall::gpu::ConsoleDescriptorKind::kConstantBuffer) {
            // A constant buffer view is placed by its address alone, so it
            // needs no resource.
            continue;
        }
        // A shader resource or unordered access view of a buffer is built from
        // the resource the address belongs to, so an address the runner does
        // not know is a table entry the host cannot read and is refused with
        // the rest of the table.
        const uint32_t element_bytes =
            inputs.element_stride != 0u ? inputs.element_stride : 4u;
        if (!LookupResourceRange(dev, decoded[i].address, resources[i], offsets[i]) ||
            offsets[i] % element_bytes != 0u) {
            return -1;
        }
    }

    // Second pass: the same write a single console descriptor takes, so a
    // staged table entry and a directly written one are the same descriptor.
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t rc = WritePlannedConsoleView(dev, heap, base_descriptor + i, decoded[i],
                                                   inputs, plans[i], resources[i], offsets[i]);
        if (rc != 0) {
            return rc;
        }
    }
    dev.root_binding_stats.DescriptorsStaged += count;
    *out_staged = count;
    return 0;
}

int32_t D3D12XboxWriteConsoleSampler(
    uint64_t device_handle,
    uint64_t heap_handle,
    uint32_t descriptor_index,
    const uint32_t words[27],
    int32_t aniso_point_mip) {
    if (!words) {
        return -1;
    }
    blackwall::gpu::HostSamplerDesc decoded{};
    if (!blackwall::gpu::DecodeConsoleSampler(words, aniso_point_mip != 0, decoded).ok()) {
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto heap_it = dev.descriptor_heaps.find(heap_handle);
    if (heap_it == dev.descriptor_heaps.end()) {
        return -2;
    }
    DescriptorHeapEntry& heap = *heap_it->second;
    if (descriptor_index >= heap.desc.NumDescriptors) {
        return -1;
    }
    // A sampler belongs in the sampler heap and nowhere else: the host's
    // sampler descriptors are a different size from its view descriptors, so
    // writing one into the other heap would corrupt both.
    if (heap.desc.Type != D3D12XBOX_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return -1;
    }

#if defined(_WIN32)
    if (dev.use_vulkan || !heap.native) {
        return -3;
    }
    uint32_t host_entry = descriptor_index;
    if (heap.mirror) {
        const auto target = heap.mirror->BeginWrite(descriptor_index);
        if (target.host_slot == blackwall::gpu::kInvalidDescriptorSlot) {
            return -4;
        }
        host_entry = target.host_slot;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap.native->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(host_entry) * heap.increment;

    // Issue #833: this console sampler write decodes the same 27-dword block
    // the sampler-create slot decodes, so its description is recorded for the
    // runtime-coverage static samplers an extended root signature appends.
    RememberConsoleSamplerDescription(decoded);
    const D3D12_SAMPLER_DESC d = HostSamplerDescToD3d12(decoded);
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev) {
        return -3;
    }
    if (heap.mirror) ClearRecycledDescriptorSlots(native_dev, heap, host_entry);
    native_dev->CreateSampler(&d, handle);
    if (heap.mirror) {
        heap.mirror->CommitWrite(descriptor_index);
        // Issue #583: a sampler slot records its kind, so a recycle clears it
        // with the null sampler and the side table never reads stale.
        heap.mirror->NoteSlotKind(descriptor_index,
                                  blackwall::gpu::DescriptorSlotKind::Sampler);
    }
    // A sampler table bound from this heap is re-resolved before the next draw.
    heap.write_generation += 1;
    return 0;
#else
    (void)aniso_point_mip;
    return -3;
#endif
}

// Issue #1198: the D3D12 primitive topology type a handle description's
// `PrimitiveTopology` word names. Zero and the triangle word keep the
// triangle default the handle path used before; a value a topology type
// defines is kept as it is.
uint32_t HandleGraphicsTopologyType(uint32_t topology) {
    return (topology >= 1u && topology <= 4u) ? topology : 3u;
}

#if defined(_WIN32)
// Issue #1198: applies the handle description's fixed-function state over the
// safe defaults the path used before the structure existed. A zero member
// keeps its documented default, so a zero-initialised description builds the
// exact description this path built before.
void ApplyHandleFixedFunction(const D3D12XBOX_GRAPHICS_PSO_DESC& src, uint32_t topology_type,
                              uint32_t rtv_fmt, uint32_t sample_count, bool has_pixel_stage,
                              D3D12_GRAPHICS_PIPELINE_STATE_DESC* pso_desc) {
    const D3D12XBOX_GRAPHICS_FIXED_FUNCTION_DESC& fx = src.FixedFunction;
    pso_desc->BlendState.AlphaToCoverageEnable = FALSE;
    pso_desc->BlendState.IndependentBlendEnable = fx.IndependentBlendEnable ? TRUE : FALSE;
    D3D12_RENDER_TARGET_BLEND_DESC& rt = pso_desc->BlendState.RenderTarget[0];
    if (fx.BlendEnable) {
        rt.BlendEnable = TRUE;
        rt.SrcBlend = static_cast<D3D12_BLEND>(fx.SrcBlend ? fx.SrcBlend : D3D12_BLEND_ONE);
        rt.DestBlend = static_cast<D3D12_BLEND>(fx.DestBlend ? fx.DestBlend : D3D12_BLEND_ZERO);
        rt.BlendOp = static_cast<D3D12_BLEND_OP>(fx.BlendOp ? fx.BlendOp : D3D12_BLEND_OP_ADD);
        rt.SrcBlendAlpha =
            static_cast<D3D12_BLEND>(fx.SrcBlendAlpha ? fx.SrcBlendAlpha : D3D12_BLEND_ONE);
        rt.DestBlendAlpha =
            static_cast<D3D12_BLEND>(fx.DestBlendAlpha ? fx.DestBlendAlpha : D3D12_BLEND_ZERO);
        rt.BlendOpAlpha =
            static_cast<D3D12_BLEND_OP>(fx.BlendOpAlpha ? fx.BlendOpAlpha : D3D12_BLEND_OP_ADD);
    }
    rt.RenderTargetWriteMask =
        static_cast<UINT8>(fx.RenderTargetWriteMask ? fx.RenderTargetWriteMask
                                                    : D3D12_COLOR_WRITE_ENABLE_ALL);
    pso_desc->SampleMask = fx.SampleMask ? fx.SampleMask : 0xFFFFFFFFu;
    pso_desc->RasterizerState.FillMode =
        static_cast<D3D12_FILL_MODE>(fx.FillMode ? fx.FillMode : D3D12_FILL_MODE_SOLID);
    pso_desc->RasterizerState.CullMode =
        static_cast<D3D12_CULL_MODE>(fx.CullMode ? fx.CullMode : D3D12_CULL_MODE_NONE);
    pso_desc->RasterizerState.FrontCounterClockwise = fx.FrontCounterClockwise ? TRUE : FALSE;
    pso_desc->RasterizerState.DepthClipEnable = fx.DepthClipDisable ? FALSE : TRUE;
    pso_desc->RasterizerState.MultisampleEnable = fx.MultisampleEnable ? TRUE : FALSE;
    pso_desc->RasterizerState.AntialiasedLineEnable = fx.AntialiasedLineEnable ? TRUE : FALSE;
    if (fx.DepthEnable) {
        pso_desc->DepthStencilState.DepthEnable = TRUE;
        pso_desc->DepthStencilState.DepthWriteMask =
            static_cast<D3D12_DEPTH_WRITE_MASK>(fx.DepthWriteMask ? fx.DepthWriteMask
                                                                   : D3D12_DEPTH_WRITE_MASK_ALL);
        pso_desc->DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(
            fx.DepthFunc ? fx.DepthFunc : D3D12_COMPARISON_FUNC_LESS);
    }
    if (fx.StencilEnable) {
        pso_desc->DepthStencilState.StencilEnable = TRUE;
        pso_desc->DepthStencilState.StencilReadMask =
            static_cast<UINT8>(fx.StencilReadMask ? fx.StencilReadMask : 0xFF);
        pso_desc->DepthStencilState.StencilWriteMask =
            static_cast<UINT8>(fx.StencilWriteMask ? fx.StencilWriteMask : 0xFF);
        D3D12_DEPTH_STENCILOP_DESC& front = pso_desc->DepthStencilState.FrontFace;
        front.StencilFailOp = static_cast<D3D12_STENCIL_OP>(
            fx.FrontFaceStencilFailOp ? fx.FrontFaceStencilFailOp : D3D12_STENCIL_OP_KEEP);
        front.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(
            fx.FrontFaceStencilDepthFailOp ? fx.FrontFaceStencilDepthFailOp
                                           : D3D12_STENCIL_OP_KEEP);
        front.StencilPassOp = static_cast<D3D12_STENCIL_OP>(
            fx.FrontFaceStencilPassOp ? fx.FrontFaceStencilPassOp : D3D12_STENCIL_OP_KEEP);
        front.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(
            fx.FrontFaceStencilFunc ? fx.FrontFaceStencilFunc : D3D12_COMPARISON_FUNC_ALWAYS);
        D3D12_DEPTH_STENCILOP_DESC& back = pso_desc->DepthStencilState.BackFace;
        back.StencilFailOp = static_cast<D3D12_STENCIL_OP>(
            fx.BackFaceStencilFailOp ? fx.BackFaceStencilFailOp : D3D12_STENCIL_OP_KEEP);
        back.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(
            fx.BackFaceStencilDepthFailOp ? fx.BackFaceStencilDepthFailOp
                                          : D3D12_STENCIL_OP_KEEP);
        back.StencilPassOp = static_cast<D3D12_STENCIL_OP>(
            fx.BackFaceStencilPassOp ? fx.BackFaceStencilPassOp : D3D12_STENCIL_OP_KEEP);
        back.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(
            fx.BackFaceStencilFunc ? fx.BackFaceStencilFunc : D3D12_COMPARISON_FUNC_ALWAYS);
    }
    pso_desc->PrimitiveTopologyType = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(topology_type);
    if (has_pixel_stage) {
        pso_desc->NumRenderTargets = 1;
        pso_desc->RTVFormats[0] = static_cast<DXGI_FORMAT>(rtv_fmt);
    }
    pso_desc->DSVFormat = static_cast<DXGI_FORMAT>(fx.DsvFormat);
    pso_desc->SampleDesc.Count = sample_count;
}
#endif

static int32_t CreateGraphicsPipelineStateHandleBody(
    uint64_t device_handle,
    const D3D12XBOX_GRAPHICS_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->VS.Bytecode || desc->VS.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto rs_it = dev.root_signatures.find(desc->RootSignatureHandle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

    // Issue #832: a graphics state with no pixel shader is the standard
    // depth-only shape. The pixel-stage lift and the vertex-to-pixel linkage
    // repair are skipped when the pixel module is absent; when it is present
    // both run exactly as before.
    const bool has_pixel_stage =
        desc->PS.Bytecode != nullptr && desc->PS.BytecodeLength != 0;
    std::vector<uint8_t> vs_in(
        static_cast<const uint8_t*>(desc->VS.Bytecode),
        static_cast<const uint8_t*>(desc->VS.Bytecode) + desc->VS.BytecodeLength);
    std::vector<uint8_t> ps_in;
    if (has_pixel_stage) {
        ps_in.assign(static_cast<const uint8_t*>(desc->PS.Bytecode),
                     static_cast<const uint8_t*>(desc->PS.Bytecode) + desc->PS.BytecodeLength);
    }

    blackwall::ShaderTranslationResult vs_tr{};
    blackwall::ShaderTranslationResult ps_tr{};
    // F49: the pixel shader this state is built from, by the console container's own
    // hash, and the learned-fallback table its lift is answered from.
    const uint64_t pixel_shader_hash =
        has_pixel_stage ? blackwall::HashShaderBytes(ps_in.data(), ps_in.size()) : 0;
    const auto learned = LearnedFallbackTable();
    // Issue #576: with the warmup switch armed, the device's lift cache is
    // consulted, so a module the device-creation preload already lifted is
    // answered from the cache rather than lifted again; with the switch off
    // this is the translation it was. The root signature blob digest is the
    // lift contract both the preload and this path key by.
    // Issue #642: the family pre-request also lifts recorded siblings into the
    // same cache, so the handle path consults it while either switch is armed.
    // The cache is held through a shared pointer because the family factory
    // captures it by value: a sibling lift job queued or running when this
    // device is destroyed keeps the cache alive instead of touching a freed one.
    std::shared_ptr<blackwall::rdna2::LiftCache> family_lift_cache;
    if ((ShimPipelineWarmupArmed() || ShimPipelineFamilyPrefetchArmed()) &&
        dev.backend != nullptr) {
        family_lift_cache = dev.backend->LiftCacheShared();
    }
    blackwall::rdna2::LiftCache* lift_cache = family_lift_cache.get();
    const uint64_t family_shader_identity =
        blackwall::HashShaderBytes(vs_in.data(), vs_in.size());
    const uint64_t lift_contract = lift_cache ? rs_it->second->lift_contract_digest : 0ull;
    if (auto st = blackwall::TranslateXboxShaderToPc(vs_in, vs_tr, lift_cache, lift_contract);
        !st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (has_pixel_stage) {
        if (auto st = blackwall::TranslateXboxShaderToPc(ps_in, ps_tr, lift_cache, lift_contract,
                                                         learned.get());
            !st.ok()) {
            return static_cast<int32_t>(st.code);
        }
    }

    // i322: the same VS-PS linkage fix on the lift the COM creation path runs,
    // before the state is built here. The re-lifted module is owned by `vs_tr`
    // and outlives the compile branches below, including the pool's deferred
    // compile, which copies it.
    if (has_pixel_stage && vs_tr.pc_bytecode.empty() == false &&
        ps_tr.pc_bytecode.empty() == false) {
        D3D12_SHADER_BYTECODE vs_bytes{vs_tr.pc_bytecode.data(), vs_tr.pc_bytecode.size()};
        D3D12_SHADER_BYTECODE ps_bytes{ps_tr.pc_bytecode.data(), ps_tr.pc_bytecode.size()};
        if (RepairGraphicsStateLinkage(
                vs_bytes, ps_bytes,
                [&vs_in, &learned, lift_cache, lift_contract](
                    const std::vector<blackwall::rdna2::ExtraOutputRow>& extra,
                    blackwall::ShaderTranslationResult* out_result) {
                    return blackwall::TranslateXboxShaderToPc(vs_in, *out_result, lift_cache,
                                                              lift_contract, learned.get(),
                                                              nullptr, &extra)
                        .ok();
                },
                &vs_tr, "handle CreateGraphicsPipelineState")) {
            vs_tr.translated_hash = blackwall::HashShaderBytes(vs_tr.pc_bytecode.data(),
                                                               vs_tr.pc_bytecode.size());
        }
    }

    const uint32_t rtv_fmt = desc->RtvFormat ? desc->RtvFormat : 28u;  // DXGI_FORMAT_R8G8B8A8_UNORM
    const uint32_t sample_count = desc->SampleCount ? desc->SampleCount : 1u;
    // Issue #1198: the cache key is folded over the complete fixed-function
    // state, so two states with the same shaders but a different blend,
    // rasterizer, depth-stencil or target shape no longer share one host PSO.
    const uint32_t topology_type = HandleGraphicsTopologyType(desc->PrimitiveTopology);
    blackwall::gpu::HandleGraphicsFixedFunctionKey fixed_key{};
    fixed_key.primitive_topology_type = topology_type;
    fixed_key.sample_mask = desc->FixedFunction.SampleMask ? desc->FixedFunction.SampleMask
                                                           : 0xFFFFFFFFu;
    fixed_key.render_target_count = has_pixel_stage ? 1u : 0u;
    for (uint32_t i = 0; i < 8; ++i) {
        fixed_key.rtv_formats[i] = 0u;
    }
    if (has_pixel_stage) {
        fixed_key.rtv_formats[0] = rtv_fmt;
    }
    fixed_key.dsv_format = desc->FixedFunction.DsvFormat;
    fixed_key.sample_count = sample_count;
#if defined(_WIN32)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC fx_desc{};
        ApplyHandleFixedFunction(*desc, topology_type, rtv_fmt, sample_count, has_pixel_stage,
                                 &fx_desc);
        const RecordedGraphicsShape fx_shape = GraphicsShapeOf(fx_desc);
        fixed_key.blend_state_hash = fx_shape.blend_state_hash;
        fixed_key.rasterizer_state_hash = fx_shape.rasterizer_state_hash;
        fixed_key.depth_stencil_state_hash = fx_shape.depth_stencil_state_hash;
    }
#endif
    const uint64_t fixed_function_digest =
        blackwall::gpu::HandleGraphicsFixedFunctionDigest(fixed_key);
    const uint64_t pso_key = GraphicsManifestPipelineKey(
        vs_tr.translated_hash, ps_tr.translated_hash, rtv_fmt, sample_count,
        rs_it->second->blob_digest, fixed_function_digest);
    // Issue #1198: the pre-existing key is kept as a diagnostic only; it no
    // longer names a cache entry or a blob.
    const uint64_t legacy_pso_key =
        vs_tr.translated_hash ^ (ps_tr.translated_hash * 1315423911ull) ^
        (desc->RootSignatureHandle << 1) ^ static_cast<uint64_t>(rtv_fmt) ^
        (static_cast<uint64_t>(sample_count) << 33);

    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_compute = false;
    entry->root_sig_handle = desc->RootSignatureHandle;
    entry->rtv_format = rtv_fmt;
    entry->sample_count = sample_count;
    entry->pso_key = pso_key;
    entry->fixed_function_key = fixed_function_digest;
    entry->legacy_pso_key = legacy_pso_key;
    entry->uses_spill_arena = vs_tr.uses_spill_arena || ps_tr.uses_spill_arena;

#if defined(_WIN32)
    auto cache_it = dev.pso_cache.find(pso_key);
    if (cache_it != dev.pso_cache.end() && cache_it->second) {
        ++dev.pso_cache_hits;
        entry->native = cache_it->second;
        entry->native->AddRef();
    } else {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev || !rs_it->second->native) {
            return -3;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
        // i311: the state is first built under the guest's own signature and
        // retried under the runtime-coverage twin only when the host refuses the
        // plain one, so a pairing that binds whole never changes shape. A twin
        // an earlier refusal built is what every later state uses from the start.
        pso_desc.pRootSignature = rs_it->second->native_extended
                                      ? rs_it->second->native_extended
                                      : rs_it->second->native;
        pso_desc.VS = {vs_tr.pc_bytecode.data(), vs_tr.pc_bytecode.size()};
        pso_desc.PS = has_pixel_stage
                          ? D3D12_SHADER_BYTECODE{ps_tr.pc_bytecode.data(),
                                                  ps_tr.pc_bytecode.size()}
                          : D3D12_SHADER_BYTECODE{};
        // Issue #1198: the same fixed-function shape the cache key folds is the
        // one the host state is built from.
        ApplyHandleFixedFunction(*desc, topology_type, rtv_fmt, sample_count, has_pixel_stage,
                                 &pso_desc);

        // C3: the attached library is asked before the driver is asked to compile,
        // and what it does not hold is compiled and stored. The name follows only
        // what the state is - both translated modules, the colour format, the
        // sample count, the serialized root signature and, since issue #1198, the
        // complete fixed-function state - so a state an earlier run stored is
        // found again, while the handles this session happens to use play no part
        // in it.
        const uint64_t library_digest = pso_key;
        const std::wstring library_name = PipelineLibraryName(library_digest);
        const blackwall::gpu::PsoTranslationCertificate translation_certificate =
            GraphicsTranslationCertificate(vs_tr, ps_tr);
        // Stage CORE-E3 (the PR #73 nit): whether the library answered this state.
        // A state it already holds is not stored again, because a store of a state
        // the library just answered neither changes what it holds nor is the miss
        // the store count is there to describe.
        bool answered_by_library = false;
        // Issue #1149: a host graphics PSO the preload sink built at device
        // creation for this book key is adopted instead of compiling the state
        // again. The reference the preloaded map held moves to the entry.
        {
            std::lock_guard<std::mutex> preload_lock(dev.preloaded_graphics_mutex);
            auto preloaded_it = dev.preloaded_graphics_psos.find(library_digest);
            if (preloaded_it != dev.preloaded_graphics_psos.end() &&
                preloaded_it->second.pso != nullptr &&
                dev.pso_cache.find(pso_key) == dev.pso_cache.end()) {
                entry->native = preloaded_it->second.pso;
                dev.preloaded_graphics_psos.erase(preloaded_it);
                answered_by_library = true;
                if (dev.preload_host_counts) {
                    dev.preload_host_counts->adopted.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (!entry->native && dev.active_library && dev.active_library->native) {
            ID3D12PipelineState* from_library = nullptr;
            const HRESULT loaded = dev.active_library->native->LoadGraphicsPipeline(
                library_name.c_str(), &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library));
            if (SUCCEEDED(loaded) && from_library) {
                ++dev.library_pso_hits;
                entry->native = from_library;
                answered_by_library = true;
            }
        }

        // A miss is a pipeline that had to be compiled, so the count follows what
        // the library did and not what the in-memory table did.
        if (!entry->native) ++dev.pso_cache_misses;
        // F29: what the library did not hold may still be on disk as this state's
        // own blob. It is handed to the driver through the description's
        // `CachedPSO`, the field the API has for a compiled state, and the vector
        // owns those bytes for as long as the description reads them.
        std::vector<uint8_t> cached_blob;
        if (!entry->native) {
            LoadPsoBlob(dev, native_dev, library_digest, cached_blob,
                        &translation_certificate);
        }
        if (!cached_blob.empty()) {
            pso_desc.CachedPSO.pCachedBlob = cached_blob.data();
            pso_desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
        }
        HRESULT hr = E_FAIL;
        const auto build = [&](std::uint64_t /*bytecode_bytes*/) -> blackwall::Status {
            // F29: the one driver compile, under the fault guard.
            hr = GuardedCreateGraphicsPipeline(
                native_dev, pso_desc, &entry->native, library_digest,
                vs_tr.translated_hash ^ ps_tr.translated_hash, true, &dev.tdr,
                family_shader_identity, &rs_it->second->serialized);
            if (FAILED(hr) || !entry->native) {
                return blackwall::Status::Error(blackwall::StatusCode::DeviceError,
                                                "CreateGraphicsPipelineState failed");
            }
            return blackwall::Status::Ok();
        };
        // N7: the second graphics pipeline entry point goes through the same
        // ceiling, so a cache miss that would cross it is refused before the
        // driver is asked. A cache hit above adds no bytes and is not measured,
        // and the pipeline this builds is cached for the device's life, so in this
        // path the bytes are held rather than handed back.
        //
        // i311: one retry under the runtime-coverage twin, shared by every
        // compile branch: the console pairing's under-bind refusal is an
        // E_INVALIDARG from whichever branch asked for the compile. A state the
        // twin built is flagged `twin_built` and is kept out of the library and
        // the disk blob: both name the state with the signature blob's digest,
        // so a later run would be answered with it from a load made under the
        // plain signature, and that run builds no twin of its own while its
        // lists bind the plain signature the twin's state does not match.
        bool twin_built = false;
        const auto retry_under_twin = [&]() {
            if (hr != E_INVALIDARG || entry->native != nullptr) return;
            if (FAILED(EnsureEntryRuntimeCoverageTwin(rs_it->second.get(), native_dev))) return;
            pso_desc.pRootSignature = rs_it->second->native_extended;
            pso_desc.CachedPSO.pCachedBlob = nullptr;
            pso_desc.CachedPSO.CachedBlobSizeInBytes = 0;
            hr = GuardedCreateGraphicsPipeline(
                native_dev, pso_desc, &entry->native, library_digest,
                vs_tr.translated_hash ^ ps_tr.translated_hash, true, &dev.tdr,
                family_shader_identity, &rs_it->second->serialized);
            twin_built = SUCCEEDED(hr) && entry->native != nullptr;
        };
        if (entry->native) {
            // The library answered it: nothing was compiled, so there are no bytes
            // to hold against the ceiling.
        } else if (PipelinePoolArmed() && !ShaderHeapCeilingArmed()) {
            // F9: the compile goes to the pool and is waited for once, for at
            // most the configured time; one the wait did not cover is built here
            // rather than waited for again. The N7 ceiling is not combined with
            // this path, because a compile that may be refused has to be the
            // caller's own.
            LoadPipelineJournalFor(dev.pipeline_cache_directory);
            if (ShimPipelineFamilyPrefetchArmed() && family_shader_identity != 0) {
                ShimPipelinePool().RecordFamily(
                    blackwall::gpu::PipelineFamilyKey{library_digest, family_shader_identity});
            }
            hr = CompileGraphicsPipelineWithPool(
                native_dev, pso_desc, library_digest, &entry->native,
                ShimFamilyCompileFactory(family_lift_cache), 0, &dev.tdr,
                family_shader_identity, &rs_it->second->serialized);
            if (FAILED(hr) || !entry->native) {
                entry->native = nullptr;
                retry_under_twin();
                if (FAILED(hr) || !entry->native) {
                    entry->native = nullptr;
                    return static_cast<int32_t>(hr != S_OK ? hr : E_FAIL);
                }
            }
        } else if (ShaderHeapCeilingArmed()) {
            const std::uint64_t shader_bytes =
                static_cast<std::uint64_t>(vs_tr.pc_bytecode.size() + ps_tr.pc_bytecode.size());
            const HRESULT ceiling_hr = CompilePipelineUnderShaderHeapCeiling(
                shader_bytes, build,
                [&]() {
                    retry_under_twin();
                    return entry->native != nullptr;
                },
                &hr);
            if (FAILED(ceiling_hr) || !entry->native) {
                entry->native = nullptr;
                return static_cast<int32_t>(ceiling_hr);
            }
        } else {
            const blackwall::Status built = build(0);
            if (!built.ok()) {
                retry_under_twin();
                if (FAILED(hr) || !entry->native) {
                    entry->native = nullptr;
                    return static_cast<int32_t>(hr);
                }
            }
        }
        // What the library did not hold is stored in it, so the next run finds it.
        // A state the library answered is not stored again: the hit already says it
        // holds the state, and storing it a second time would count as a store for
        // a pipeline that was never compiled. A state the twin built is not stored
        // either, for the reason the flag carries above.
        if (!twin_built && !answered_by_library && dev.active_library &&
            dev.active_library->native) {
            if (SUCCEEDED(dev.active_library->native->StorePipeline(library_name.c_str(),
                                                                    entry->native))) {
                ++dev.library_pso_stores;
            }
        }
        // F9: the state is recorded in the run's pipeline book, with the console
        // shader blobs it was built from, so the offline warm-up can translate
        // them without this title.
        {
            const blackwall::gpu::PipelineBookHostIdentity book_host_identity =
                ShimBackendBookHostIdentity(dev.backend.get());
            // Issue #1149: the full graphics state shape, the serialized root
            // signature and the translation certificate are recorded beside
            // the entry, so a later preload on the same host rebuilds this
            // host graphics PSO at device creation and the frame adopts it.
            const RecordedGraphicsShape graphics_shape = GraphicsShapeOf(pso_desc);
            RecordGraphicsPipelineInBook(ShimPipelineBookDirectory(), library_digest, vs_in,
                                         ps_in, vs_tr, ps_tr, rtv_fmt, pso_desc.SampleDesc.Count,
                                         rs_it->second->lift_contract_digest,
                                         &book_host_identity, &graphics_shape,
                                         &rs_it->second->serialized);
        }
        // F29: a state this run compiled has its blob written for the next run, and
        // is tracked as resident so a later sweep can tell a state the frame draws
        // with from one it never touches. A state the twin built stays out of it:
        // the digest names the signature blob, and a later run that loads the blob
        // under the plain signature builds no twin of its own to match it.
        if (!twin_built && !answered_by_library && cached_blob.empty()) {
            PersistPsoBlob(dev, native_dev, library_digest, entry->native,
                           &translation_certificate);
        }
        entry->native->AddRef();
        dev.pso_cache[pso_key] = entry->native;
        dev.pso_cache_key_of_digest[library_digest] = pso_key;
        // Issue #997: a depth-only graphics state is the cull-chain shape, so its
        // culling role travels with it into the residency tracker.
        TrackPsoResidency(dev, library_digest, /*compute=*/false, GraphicsChainRoleOf(pso_desc));
    }
#endif

    const uint64_t handle = dev.next_pso_handle++;
    dev.psos[handle] = std::move(entry);
    *out_pso_handle = handle;
    // F49: the state names the pixel shader it was built from, so a removal that
    // stops in a draw with this state can learn that shader. This path holds
    // `g_mutex`, so the device state it already has is used directly.
    dev.tdr.RecordPixelShader(handle, pixel_shader_hash);
    // F29: a run that streams meets a sweep every so often rather than on every
    // state it builds, so walking the table stays off the frame.
    if (PsoEvictionArmed()) {
        ++dev.pso_created;
        // A sweep is due when the device holds more graphics states than its ceiling,
        // and otherwise only every so often, so a run that stays under it never pays
        // for a walk of the table.
        if (dev.pso_created % 64u == 0u ||
            dev.pso_residency.resident_graphics() > dev.pso_residency.ceiling_graphics()) {
            SweepPsoResidency(dev);
        }
    }
    // F57: the commit-headroom guard rides the same cadence, so a run that is
    // committing states faster than it sheds them learns it here, while there
    // is still something cold to give back.
    ShedForCommitHeadroom(dev);
    return 0;
}

int32_t D3D12XboxCreateGraphicsPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_GRAPHICS_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    const int32_t result =
        CreateGraphicsPipelineStateHandleBody(device_handle, desc, out_pso_handle);
    NoteHudPsoOutcome(result == 0);
    return result;
}

static int32_t CreateComputePipelineStateHandleBody(
    uint64_t device_handle,
    const D3D12XBOX_COMPUTE_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->CS.Bytecode || desc->CS.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto rs_it = dev.root_signatures.find(desc->RootSignatureHandle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

    std::vector<uint8_t> cs_in(
        static_cast<const uint8_t*>(desc->CS.Bytecode),
        static_cast<const uint8_t*>(desc->CS.Bytecode) + desc->CS.BytecodeLength);
    blackwall::ShaderTranslationResult cs_tr{};
    // Issue #576: with the warmup switch armed, the device's lift cache is
    // consulted, so a module the device-creation preload already lifted is
    // answered from the cache rather than lifted again.
    blackwall::rdna2::LiftCache* lift_cache =
        (ShimPipelineWarmupArmed() && dev.backend != nullptr) ? &dev.backend->LiftCache()
                                                              : nullptr;
    if (auto st = blackwall::TranslateXboxShaderToPc(
            cs_in, cs_tr, lift_cache,
            lift_cache ? rs_it->second->lift_contract_digest : 0ull);
        !st.ok()) {
        return static_cast<int32_t>(st.code);
    }

    const uint64_t pso_key = cs_tr.translated_hash ^ (desc->RootSignatureHandle << 3) ^ 0xC0DE0001ull;
    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_compute = true;
    entry->root_sig_handle = desc->RootSignatureHandle;
    entry->pso_key = pso_key;
    // Issue #746: the digest the pipeline book names this compute state by is
    // computed before the cache lookup, so a handle served from the PSO cache
    // carries the same digest as the one that built the state and a dispatch
    // through either records the drawn hot set.
    const uint64_t library_digest =
        CacheFold(CacheFold(cs_tr.translated_hash, 0xC0DE0001ull), rs_it->second->blob_digest);
    const blackwall::gpu::PsoTranslationCertificate translation_certificate =
        ComputeTranslationCertificate(cs_tr);
    entry->state_digest = library_digest;
    entry->uses_spill_arena = cs_tr.uses_spill_arena;
    // Issue #575: the compute shape recorded beside a contained driver fault.
    const uint32_t compute_shape =
        ComputeShapeFrom(cs_tr.uses_spill_arena, rs_it->second->uses_descriptor_table);
    // Issue #96: the arena of a spill-using device is made when the state that
    // reads it is made, so the buffer a dispatch writes is never created in the
    // middle of a submission.
    if (entry->uses_spill_arena) {
        if (auto* arena_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice())) {
            dev.EnsureSpillArena(arena_dev);
        }
    }

#if defined(_WIN32)
    // Issue #1107: a host compute PSO the preload sink built at device creation
    // for this state digest is adopted as the state cache entry instead of
    // compiling the state again.
    {
        std::lock_guard<std::mutex> preload_lock(dev.preloaded_compute_mutex);
        auto preloaded_it = dev.preloaded_compute_psos.find(library_digest);
        if (preloaded_it != dev.preloaded_compute_psos.end() && preloaded_it->second != nullptr &&
            dev.pso_cache.find(pso_key) == dev.pso_cache.end()) {
            dev.pso_cache[pso_key] = preloaded_it->second;
            dev.pso_cache_key_of_digest[library_digest] = pso_key;
            dev.preloaded_compute_psos.erase(preloaded_it);
            if (dev.preload_host_counts) {
                dev.preload_host_counts->adopted.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    auto cache_it = dev.pso_cache.find(pso_key);
    if (cache_it != dev.pso_cache.end() && cache_it->second) {
        ++dev.pso_cache_hits;
        entry->native = cache_it->second;
        entry->native->AddRef();
    } else {
        // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
        if (!native_dev || !rs_it->second->native) {
            return -3;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        // i311: the compute state is first built under the guest's own signature
        // and retried under the runtime-coverage twin only on a refusal, like the
        // graphics one. A twin an earlier refusal built is what every later
        // state uses from the start.
        pso_desc.pRootSignature = rs_it->second->native_extended
                                      ? rs_it->second->native_extended
                                      : rs_it->second->native;
        pso_desc.CS = {cs_tr.pc_bytecode.data(), cs_tr.pc_bytecode.size()};
        // C3: the attached library is asked first, and what it does not hold is
        // compiled and stored. The name follows the translated module and the
        // serialized root signature only, so it is the same in a later run.
        const std::wstring library_name = PipelineLibraryName(library_digest);
        if (dev.active_library && dev.active_library->native) {
            ID3D12PipelineState* from_library = nullptr;
            const HRESULT loaded = dev.active_library->native->LoadComputePipeline(
                library_name.c_str(), &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&from_library));
            if (SUCCEEDED(loaded) && from_library) {
                ++dev.library_pso_hits;
                entry->native = from_library;
            }
        }
        if (!entry->native) ++dev.pso_cache_misses;
        // F29: a compute state has its own blob too, so a dispatch the title runs
        // on every boot is answered without a compile. A compute state is never
        // evicted, so its blob is written but the state stays resident.
        std::vector<uint8_t> cached_blob;
        if (!entry->native) {
            LoadPsoBlob(dev, native_dev, library_digest, cached_blob,
                        &translation_certificate);
        }
        if (!cached_blob.empty()) {
            pso_desc.CachedPSO.pCachedBlob = cached_blob.data();
            pso_desc.CachedPSO.CachedBlobSizeInBytes = cached_blob.size();
        }
        if (!entry->native) {
            HRESULT hr = E_FAIL;
            // i311: the refusal the console pairing's under-bind gets is answered
            // with one retry under the runtime-coverage twin. A state the twin
            // built is flagged and kept out of the library and the disk blob
            // below: both name the state with the signature blob's digest, so a
            // later run would be answered with it from a load made under the
            // plain signature, and that run builds no twin of its own while its
            // dispatch binds the plain signature the twin's state does not
            // match.
            bool twin_built = false;
            const auto retry_under_twin = [&]() {
                if (hr != E_INVALIDARG || entry->native != nullptr) return;
                if (FAILED(EnsureEntryRuntimeCoverageTwin(rs_it->second.get(), native_dev))) return;
                pso_desc.pRootSignature = rs_it->second->native_extended;
                pso_desc.CachedPSO.pCachedBlob = nullptr;
                pso_desc.CachedPSO.CachedBlobSizeInBytes = 0;
                hr = GuardedCreateComputePipeline(
                    native_dev, pso_desc, &entry->native, library_digest, cs_tr.translated_hash,
                    compute_shape, &dev.pso_refused, &dev.tdr);
                twin_built = SUCCEEDED(hr) && entry->native != nullptr;
            };
            if (ShaderHeapCeilingArmed()) {
                // N7: the handle compute build goes through the same ceiling
                // decision as the handle graphics build, in the same order and
                // charging the compute shader bytecode only. The state this
                // builds is cached for the device's life, so the bytes are held
                // rather than handed back, as the graphics handle path holds
                // them.
                const std::uint64_t shader_bytes =
                    static_cast<std::uint64_t>(cs_tr.pc_bytecode.size());
                const auto build = [&](std::uint64_t /*bytecode_bytes*/) -> blackwall::Status {
                    hr = GuardedCreateComputePipeline(
                        native_dev, pso_desc, &entry->native, library_digest,
                        cs_tr.translated_hash, compute_shape, &dev.pso_refused, &dev.tdr);
                    if (FAILED(hr) || !entry->native) {
                        return blackwall::Status::Error(blackwall::StatusCode::DeviceError,
                                                        "CreateComputePipelineState failed");
                    }
                    return blackwall::Status::Ok();
                };
                const HRESULT ceiling_hr = CompilePipelineUnderShaderHeapCeiling(
                    shader_bytes, build,
                    [&]() {
                        retry_under_twin();
                        return entry->native != nullptr;
                    },
                    &hr);
                if (FAILED(ceiling_hr) || !entry->native) {
                    entry->native = nullptr;
                    return static_cast<int32_t>(ceiling_hr);
                }
            } else {
                hr = GuardedCreateComputePipeline(
                    native_dev, pso_desc, &entry->native, library_digest, cs_tr.translated_hash,
                    compute_shape, &dev.pso_refused, &dev.tdr);
                retry_under_twin();
                if (FAILED(hr) || !entry->native) {
                    return static_cast<int32_t>(hr);
                }
            }
            if (!twin_built && dev.active_library && dev.active_library->native) {
                if (SUCCEEDED(dev.active_library->native->StorePipeline(library_name.c_str(),
                                                                       entry->native))) {
                    ++dev.library_pso_stores;
                }
            }
            if (!twin_built && cached_blob.empty()) {
                PersistPsoBlob(dev, native_dev, library_digest, entry->native,
                               &translation_certificate);
            }
        }
        // Issue #746: the built state is recorded in the run's pipeline book,
        // with the console compute shader blob it was built from. The digest
        // the book names it by is the state_digest set above for both paths.
        {
            const blackwall::gpu::PipelineBookHostIdentity book_host_identity =
                ShimBackendBookHostIdentity(dev.backend.get());
            RecordComputePipelineInBook(ShimPipelineBookDirectory(), library_digest, cs_in, cs_tr,
                                        rs_it->second->lift_contract_digest,
                                        rs_it->second->serialized, &book_host_identity);
        }
        entry->native->AddRef();
        dev.pso_cache[pso_key] = entry->native;
        dev.pso_cache_key_of_digest[library_digest] = pso_key;
        TrackPsoResidency(dev, library_digest, /*compute=*/true);
        // F57: warm-up compiles states in batches before the first frame, which
        // is where a run commits the most, so the commit-headroom guard checks
        // here too: the shed happens while there is still something cold to
        // give back, not after a creation has already failed.
        ShedForCommitHeadroom(dev);
    }
#endif

    const uint64_t handle = dev.next_pso_handle++;
    dev.psos[handle] = std::move(entry);
    *out_pso_handle = handle;
    return 0;
}

int32_t D3D12XboxCreateComputePipelineState(
    uint64_t device_handle,
    const D3D12XBOX_COMPUTE_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    const int32_t result =
        CreateComputePipelineStateHandleBody(device_handle, desc, out_pso_handle);
    NoteHudPsoOutcome(result == 0);
    return result;
}

int32_t D3D12XboxDestroyPipelineState(uint64_t device_handle, uint64_t pso_handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    return it->second->psos.erase(pso_handle) > 0 ? 0 : -2;
}

int32_t D3D12XboxDispatchCompute(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t group_x,
    uint32_t group_y,
    uint32_t group_z,
    const uint32_t* root_constants,
    uint32_t root_constant_count,
    void* out_uav_data,
    uint32_t uav_byte_size) {
    if (group_x == 0 || group_y == 0 || group_z == 0 || !out_uav_data || uav_byte_size == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto pso_it = dev.psos.find(pso_handle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_compute) {
        return -2;
    }
    auto rs_it = dev.root_signatures.find(pso_it->second->root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev || !pso_it->second->native || !rs_it->second->native) {
        return -3;
    }

    // Stage CORE-E3: a device the host has removed is not asked to run anything,
    // and the reason it gave is what the call answers with. The commands are
    // recorded before the check so the ring names what the device was last asked
    // to do even when the answer is a refusal.
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE, 0, pso_handle,
                   pso_it->second->root_sig_handle, 0);
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_DISPATCH, 0, pso_handle,
                   pso_it->second->root_sig_handle, group_x);
    const HRESULT pre_submit_reason = native_dev->GetDeviceRemovedReason();
    if (pre_submit_reason != S_OK) {
        MarkRemovedWithDevice(native_dev, &dev.tdr, static_cast<int32_t>(pre_submit_reason));
        return static_cast<int32_t>(pre_submit_reason);
    }

    // Issue #746: a dispatch bind is the compute state's use, so the state's
    // digest joins the drawn hot set once the dispatch has passed validation.
    // The digest the book names the state by is its manifest pipeline key too
    // (issue #852), so the line carries the same value in both columns. The
    // device lock is already held, so the hot set takes its lock-free record
    // directly and the residency tracker keeps its own lock.
    if (pso_it->second->state_digest != 0) {
        if (!ShimDrawnHotsetDirectory().empty()) {
            ShimDrawnHotset().RecordComputeDispatch(pso_it->second->state_digest,
                                                    pso_it->second->state_digest);
        }
        dev.pso_residency.MarkDrawn(pso_it->second->state_digest);
    }

    // Issue #96: the arena is made before this dispatch records anything, so a
    // resource the submission reads is never created under the open list.
    const bool wants_arena = pso_it->second->uses_spill_arena &&
                             rs_it->second->spill_param_idx >= 0;
    const bool have_arena = wants_arena && dev.EnsureSpillArena(native_dev);
    // A state that spills has to have somewhere to spill. Its own accesses name
    // UAV register 1, so a submission that leaves that register unbound is a
    // fault on the GPU rather than a failing call: the dispatch is refused
    // instead, and counted, so the title hears about it.
    if (pso_it->second->uses_spill_arena && !have_arena) {
        g_spill_arena_unbound.fetch_add(1, std::memory_order_relaxed);
        return -5;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    ID3D12Resource* uav_buf = nullptr;
    ID3D12Resource* rb_buf = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;

    auto cleanup = [&]() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (rb_buf) rb_buf->Release();
        if (uav_buf) uav_buf->Release();
        if (cmd) cmd->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
    };

    const uint64_t aligned_bytes = AlignUp(uav_byte_size, 256);

    HRESULT hr = native_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_it->second->native, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cmd));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES def_heap{};
    def_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC uav_desc{};
    uav_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    uav_desc.Width = aligned_bytes;
    uav_desc.Height = 1;
    uav_desc.DepthOrArraySize = 1;
    uav_desc.MipLevels = 1;
    uav_desc.Format = DXGI_FORMAT_UNKNOWN;
    uav_desc.SampleDesc.Count = 1;
    uav_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uav_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    hr = native_dev->CreateCommittedResource(
        &def_heap, D3D12_HEAP_FLAG_NONE, &uav_desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&uav_buf));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc = uav_desc;
    rb_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = native_dev->CreateCommittedResource(
        &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rb_buf));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    // i311: the PSO above was built under the twin when the signature has one,
    // so the list binds the same signature the state names.
    cmd->SetComputeRootSignature(rs_it->second->native_extended
                                     ? rs_it->second->native_extended
                                     : rs_it->second->native);
    if (rs_it->second->bindless) {
        // The console's own root parameters, bound as the title bound them and
        // published here, immediately before the dispatch: a table whose heap
        // moved since it was bound is resolved again at this point and not
        // earlier.
        ApplyRootBindings(dev, *rs_it->second, cmd, /*compute=*/true);
    } else if (rs_it->second->constants_param_idx >= 0 && root_constants &&
               root_constant_count > 0) {
        const uint32_t n =
            (std::min)(root_constant_count, rs_it->second->desc.NumRootConstants32Bit);
        cmd->SetComputeRoot32BitConstants(
            static_cast<UINT>(rs_it->second->constants_param_idx), n, root_constants, 0);
    }
    if (rs_it->second->uav0_param_idx >= 0) {
        cmd->SetComputeRootUnorderedAccessView(
            static_cast<UINT>(rs_it->second->uav0_param_idx), uav_buf->GetGPUVirtualAddress());
    }
    // Issue #96: a program that spills registers reads and writes the arena at
    // UAV register 1, so it is bound right before the dispatch that needs it -
    // and a program that spills with nowhere to put its spills is counted rather
    // than run against a register that was never bound.
    if (pso_it->second->uses_spill_arena) {
        cmd->SetComputeRootUnorderedAccessView(
            static_cast<UINT>(rs_it->second->spill_param_idx),
            dev.spill_arena->GetGPUVirtualAddress());
        g_spill_arena_bound.fetch_add(1, std::memory_order_relaxed);
    }
    cmd->Dispatch(group_x, group_y, group_z);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = uav_buf;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd->ResourceBarrier(1, &barrier);
    cmd->CopyBufferRegion(rb_buf, 0, uav_buf, 0, uav_byte_size);

    hr = cmd->Close();
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    ID3D12CommandList* lists[] = {cmd};
    dev.tdr.RecordSubmit();
    queue->ExecuteCommandLists(1, lists);

    hr = native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!ev) { cleanup(); return -4; }
    hr = queue->Signal(fence, 1);
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
    // Stage CORE-E3: the submission is only read back if the device survived it.
    const HRESULT post_submit_reason = native_dev->GetDeviceRemovedReason();
    if (post_submit_reason != S_OK) {
        MarkRemovedWithDevice(native_dev, &dev.tdr, static_cast<int32_t>(post_submit_reason));
        cleanup();
        return static_cast<int32_t>(post_submit_reason);
    }

    void* mapped = nullptr;
    D3D12_RANGE range{0, uav_byte_size};
    hr = rb_buf->Map(0, &range, &mapped);
    if (FAILED(hr) || !mapped) { cleanup(); return static_cast<int32_t>(hr); }
    std::memcpy(out_uav_data, mapped, uav_byte_size);
    D3D12_RANGE empty_range{0, 0};
    rb_buf->Unmap(0, &empty_range);

    cleanup();
    return 0;
#else
    (void)root_constants;
    (void)root_constant_count;
    return -3;
#endif
}

int32_t D3D12XboxRenderWithPipelineState(
    uint64_t device_handle,
    uint64_t pso_handle,
    uint32_t width,
    uint32_t height,
    uint32_t vertex_count,
    const char* optional_ppm_path,
    uint64_t* out_pixel_hash) {
    if (width == 0 || height == 0 || vertex_count == 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    auto pso_it = dev.psos.find(pso_handle);
    if (pso_it == dev.psos.end() || pso_it->second->is_compute) {
        return -2;
    }
    auto rs_it = dev.root_signatures.find(pso_it->second->root_sig_handle);
    if (rs_it == dev.root_signatures.end()) {
        return -2;
    }

#if defined(_WIN32)
    // A device the Vulkan backend answers has no host D3D12 device behind it, so
    // the D3D12 objects below cannot be made: the call says which case it is
    // instead of reaching through a null backend.
    if (!dev.backend) return -3;
    auto* native_dev = static_cast<ID3D12Device*>(dev.backend->NativeDevice());
    if (!native_dev || !pso_it->second->native || !rs_it->second->native) {
        return -3;
    }

    // Stage CORE-E3: the frame's commands are recorded in the ring, and the same
    // set is recorded when the device has been removed so the report names what
    // it was last asked to draw.
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_SET_PIPELINE_STATE, 0, pso_handle,
                   pso_it->second->root_sig_handle, 0);
    dev.tdr.Record(D3D12XBOX_COMMAND_KIND_DRAW_INSTANCED, 0, pso_handle,
                   pso_it->second->root_sig_handle, vertex_count);
    const HRESULT pre_submit_reason = native_dev->GetDeviceRemovedReason();
    if (pre_submit_reason != S_OK) {
        MarkRemovedWithDevice(native_dev, &dev.tdr, static_cast<int32_t>(pre_submit_reason));
        return static_cast<int32_t>(pre_submit_reason);
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    ID3D12DescriptorHeap* rtv_heap = nullptr;
    ID3D12Resource* rt = nullptr;
    ID3D12Resource* resolved = nullptr;
    ID3D12Resource* rb = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE ev = nullptr;

    auto cleanup = [&]() {
        if (ev) CloseHandle(ev);
        if (fence) fence->Release();
        if (rb) rb->Release();
        if (resolved) resolved->Release();
        if (rt) rt->Release();
        if (rtv_heap) rtv_heap->Release();
        if (cmd) cmd->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
    };

    HRESULT hr = native_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    hr = native_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_it->second->native, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&cmd));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hr = native_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtv_heap));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_HEAP_PROPERTIES def_heap{};
    def_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = width;
    rt_desc.Height = height;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = static_cast<DXGI_FORMAT>(pso_it->second->rtv_format);
    rt_desc.SampleDesc.Count = pso_it->second->sample_count ? pso_it->second->sample_count : 1u;
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_CLEAR_VALUE cv{};
    cv.Format = rt_desc.Format;
    cv.Color[0] = 0.05f;
    cv.Color[1] = 0.07f;
    cv.Color[2] = 0.11f;
    cv.Color[3] = 1.0f;

    hr = native_dev->CreateCommittedResource(
        &def_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rt));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    native_dev->CreateRenderTargetView(rt, nullptr, rtv_handle);

    // Issue #1117: a multisampled state resolves to a single-sample target
    // before the readback copy; a single-sample state copies its target as it
    // always did.
    if (rt_desc.SampleDesc.Count > 1u) {
        D3D12_RESOURCE_DESC resolve_desc = rt_desc;
        resolve_desc.SampleDesc.Count = 1;
        resolve_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        hr = native_dev->CreateCommittedResource(
            &def_heap, D3D12_HEAP_FLAG_NONE, &resolve_desc,
            D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resolved));
        if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    }

    const uint64_t row_pitch = AlignUp(static_cast<uint64_t>(width) * 4ull, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const uint64_t rb_size = row_pitch * height;
    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = rb_size;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    hr = native_dev->CreateCommittedResource(
        &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&rb));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    // i311: same pairing rule as the compute bind above.
    cmd->SetGraphicsRootSignature(rs_it->second->native_extended
                                      ? rs_it->second->native_extended
                                      : rs_it->second->native);
    // A console root signature is published right before the draw, which is
    // where the console publishes it too.
    ApplyRootBindings(dev, *rs_it->second, cmd, /*compute=*/false);
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
    cmd->OMSetRenderTargets(1, &rtv_handle, FALSE, nullptr);
    cmd->ClearRenderTargetView(rtv_handle, cv.Color, 0, nullptr);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(vertex_count, 1, 0, 0);

    ID3D12Resource* copy_source = rt;
    if (resolved) {
        D3D12_RESOURCE_BARRIER to_resolve{};
        to_resolve.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_resolve.Transition.pResource = rt;
        to_resolve.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to_resolve.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        to_resolve.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmd->ResourceBarrier(1, &to_resolve);
        cmd->ResolveSubresource(resolved, 0, rt, 0, rt_desc.Format);
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = resolved;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmd->ResourceBarrier(1, &to_copy);
        copy_source = resolved;
    } else {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = rt;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmd->ResourceBarrier(1, &barrier);
    }

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = rt_desc.Format;
    dst.PlacedFootprint.Footprint.Width = width;
    dst.PlacedFootprint.Footprint.Height = height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(row_pitch);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = copy_source;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    hr = cmd->Close();
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ID3D12CommandList* lists[] = {cmd};
    dev.tdr.RecordSubmit();
    queue->ExecuteCommandLists(1, lists);

    hr = native_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (FAILED(hr)) { cleanup(); return static_cast<int32_t>(hr); }
    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!ev) { cleanup(); return -4; }
    queue->Signal(fence, 1);
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
    // Stage CORE-E3: the frame is only read back if the device survived it.
    const HRESULT post_submit_reason = native_dev->GetDeviceRemovedReason();
    if (post_submit_reason != S_OK) {
        MarkRemovedWithDevice(native_dev, &dev.tdr, static_cast<int32_t>(post_submit_reason));
        cleanup();
        return static_cast<int32_t>(post_submit_reason);
    }

    void* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(rb_size)};
    hr = rb->Map(0, &range, &mapped);
    if (FAILED(hr) || !mapped) { cleanup(); return static_cast<int32_t>(hr); }

    blackwall::FrameBufferRgba8 frame{};
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<size_t>(width) * height * 4ull);
    const auto* src_bytes = static_cast<const uint8_t*>(mapped);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * width * 4ull,
                    src_bytes + static_cast<size_t>(y) * row_pitch,
                    static_cast<size_t>(width) * 4ull);
    }
    D3D12_RANGE empty_range{0, 0};
    rb->Unmap(0, &empty_range);

    if (out_pixel_hash) {
        *out_pixel_hash = frame.ComputeFnv1aHash();
    }
    if (optional_ppm_path && optional_ppm_path[0] != '\0') {
        auto st = frame.WritePpm(optional_ppm_path);
        if (!st.ok()) {
            cleanup();
            return static_cast<int32_t>(st.code);
        }
    }
    cleanup();
    return 0;
#else
    (void)optional_ppm_path;
    (void)out_pixel_hash;
    return -3;
#endif
}

int32_t D3D12XboxCreateRaytracingPipelineState(
    uint64_t device_handle,
    const D3D12XBOX_RAYTRACING_PSO_DESC* desc,
    uint64_t* out_pso_handle) {
    if (!desc || !out_pso_handle || !desc->DxilLibrary.Bytecode ||
        desc->DxilLibrary.BytecodeLength == 0) {
        return -1;
    }
    *out_pso_handle = 0;

    const auto* bytes = static_cast<const uint8_t*>(desc->DxilLibrary.Bytecode);
    std::vector<uint8_t> raw(bytes, bytes + desc->DxilLibrary.BytecodeLength);
    blackwall::ShaderTranslationResult translated{};
    auto st = blackwall::TranslateXboxShaderToPc(raw, translated);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (translated.source_info.kind != blackwall::ShaderContainerKind::Dxil) {
        return static_cast<int32_t>(blackwall::StatusCode::ShaderError);
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *it->second;
    if (desc->GlobalRootSignatureHandle != 0 &&
        dev.root_signatures.find(desc->GlobalRootSignatureHandle) == dev.root_signatures.end()) {
        return -2;
    }

    auto entry = std::make_unique<PipelineStateEntry>();
    entry->is_raytracing = true;
    entry->root_sig_handle = desc->GlobalRootSignatureHandle;
    entry->pso_key = translated.translated_hash ^
                     (static_cast<uint64_t>(desc->MaxPayloadSizeInBytes) << 32) ^
                     desc->MaxTraceRecursionDepth;
    entry->max_payload_bytes = desc->MaxPayloadSizeInBytes;
    entry->max_attribute_bytes = desc->MaxAttributeSizeInBytes;
    entry->max_recursion_depth = desc->MaxTraceRecursionDepth;
#if defined(_WIN32)
    // When Hardware DXR (Tier >= 1.0) is available, attempt to create a native
    // ID3D12StateObject; fall back to software DXR backing on synthetic libs.
    if (dev.backend && dev.backend->AdapterInfo().raytracing_tier >= 10 &&
        dev.backend->NativeDevice5()) {
        auto* dev5 = static_cast<ID3D12Device5*>(dev.backend->NativeDevice5());

        D3D12_DXIL_LIBRARY_DESC lib_desc{};
        lib_desc.DXILLibrary.pShaderBytecode = translated.pc_bytecode.data();
        lib_desc.DXILLibrary.BytecodeLength = translated.pc_bytecode.size();
        lib_desc.NumExports = 0;
        lib_desc.pExports = nullptr;

        D3D12_RAYTRACING_SHADER_CONFIG shader_cfg{};
        shader_cfg.MaxPayloadSizeInBytes = desc->MaxPayloadSizeInBytes;
        shader_cfg.MaxAttributeSizeInBytes = desc->MaxAttributeSizeInBytes;

        D3D12_RAYTRACING_PIPELINE_CONFIG pipe_cfg{};
        pipe_cfg.MaxTraceRecursionDepth = desc->MaxTraceRecursionDepth;

        D3D12_STATE_SUBOBJECT subobjects[4]{};
        UINT subobject_count = 0;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
        subobjects[subobject_count].pDesc = &lib_desc;
        ++subobject_count;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
        subobjects[subobject_count].pDesc = &shader_cfg;
        ++subobject_count;

        subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
        subobjects[subobject_count].pDesc = &pipe_cfg;
        ++subobject_count;

        D3D12_GLOBAL_ROOT_SIGNATURE global_rs{};
        if (desc->GlobalRootSignatureHandle != 0) {
            auto rs_it = dev.root_signatures.find(desc->GlobalRootSignatureHandle);
            if (rs_it != dev.root_signatures.end() && rs_it->second->native) {
                global_rs.pGlobalRootSignature = rs_it->second->native;
                subobjects[subobject_count].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
                subobjects[subobject_count].pDesc = &global_rs;
                ++subobject_count;
            }
        }

        D3D12_STATE_OBJECT_DESC so_desc{};
        so_desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
        so_desc.NumSubobjects = subobject_count;
        so_desc.pSubobjects = subobjects;

        ID3D12StateObject* native_so = nullptr;
        if (SUCCEEDED(dev5->CreateStateObject(&so_desc, __uuidof(ID3D12StateObject),
                                              reinterpret_cast<void**>(&native_so)))) {
            entry->native_state_object = native_so;
        }
    }
#endif
    ++dev.pso_cache_misses;
    const uint64_t h = dev.next_pso_handle++;
    dev.psos.emplace(h, std::move(entry));
    *out_pso_handle = h;
    return 0;
}

int32_t D3D12XboxGetShaderIdentifier(
    uint64_t device_handle,
    uint64_t rtpso_handle,
    const char* export_name,
    void* out_identifier_32bytes) {
    if (!export_name || export_name[0] == '\0' || !out_identifier_32bytes) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    const auto& dev = *dev_it->second;
    auto pso_it = dev.psos.find(rtpso_handle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_raytracing) {
        return -2;
    }
    const auto& rtpso = *pso_it->second;

#if defined(_WIN32)
    if (rtpso.native_state_object) {
        ID3D12StateObjectProperties* props = nullptr;
        if (SUCCEEDED(rtpso.native_state_object->QueryInterface(
                __uuidof(ID3D12StateObjectProperties), reinterpret_cast<void**>(&props))) &&
            props) {
            const int wlen = MultiByteToWideChar(CP_UTF8, 0, export_name, -1, nullptr, 0);
            if (wlen > 0) {
                std::wstring wname(static_cast<size_t>(wlen), L'\0');
                MultiByteToWideChar(CP_UTF8, 0, export_name, -1, wname.data(), wlen);
                const void* id = props->GetShaderIdentifier(wname.c_str());
                if (id) {
                    std::memcpy(out_identifier_32bytes, id, 32);
                    props->Release();
                    return 0;
                }
            }
            props->Release();
            return -4;
        }
    }
#endif

    // Deterministic synthetic 32-byte shader identifier for software DXR fallback.
    uint64_t h = 0xCBF29CE484222325ull ^ rtpso.pso_key;
    for (const char* p = export_name; *p != '\0'; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 0x100000001B3ull;
    }
    auto* out = static_cast<uint8_t*>(out_identifier_32bytes);
    for (size_t i = 0; i < 4; ++i) {
        const uint64_t mixed = h ^ (0x9E3779B97F4A7C15ull * (i + 1));
        std::memcpy(out + i * 8, &mixed, 8);
    }
    return 0;
}

int32_t D3D12XboxDispatchRays(
    uint64_t device_handle,
    const D3D12XBOX_DISPATCH_RAYS_DESC* desc,
    const char* optional_ppm_path,
    D3D12XBOX_DISPATCH_RAYS_RESULT* out_result) {
    if (!desc || desc->Width == 0 || desc->Height == 0) {
        return -1;
    }
    const uint32_t depth = desc->Depth == 0 ? 1u : desc->Depth;

    // Validate D3D12 SBT alignment rules when GPU virtual addresses are supplied.
    if (desc->RayGenerationShaderRecord.StartAddress != 0) {
        if ((desc->RayGenerationShaderRecord.StartAddress % 32ull) != 0 ||
            desc->RayGenerationShaderRecord.SizeInBytes < 32ull) {
            return -1;
        }
    }
    const D3D12XBOX_SHADER_RECORD_RANGE tables[3] = {
        desc->MissShaderTable,
        desc->HitGroupTable,
        desc->CallableShaderTable,
    };
    for (const auto& tbl : tables) {
        if (tbl.StartAddress != 0 && (tbl.StartAddress % 64ull) != 0) {
            return -1;
        }
        if (tbl.StrideInBytes != 0 && (tbl.StrideInBytes % 32ull) != 0) {
            return -1;
        }
    }

    if (out_result) {
        std::memset(out_result, 0, sizeof(*out_result));
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    auto& dev = *dev_it->second;
    auto pso_it = dev.psos.find(desc->RaytracingPsoHandle);
    if (pso_it == dev.psos.end() || !pso_it->second->is_raytracing) {
        return -2;
    }
    // i751: the unbuilt-structure policy. With the switch armed, a dispatch
    // that names a structure with no build generation (or one still held) is
    // dropped: the host dispatch is never issued, the outputs are cleared and
    // the call answers the empty valid root.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
        blackwall::ConsultRtUnbuiltPolicy(desc->TlasHandle, false, rt_policy,
                                          "D3D12XboxDispatchRays")
            .drop) {
        if (out_result) {
            std::memset(out_result, 0, sizeof(*out_result));
        }
        return 0;
    }
    auto as_it = dev.accel_structs.find(desc->TlasHandle);
    if (as_it == dev.accel_structs.end()) {
        return -2;
    }
    const auto& rtpso = *pso_it->second;
    const auto& tlas = *as_it->second;

#if defined(_WIN32)
    // Hardware DXR path when native RTPSO, native TLAS, and GPU SBT are all present.
    if (dev.backend && dev.backend->AdapterInfo().raytracing_tier >= 10 &&
        dev.backend->NativeDevice5() && rtpso.native_state_object &&
        tlas.dxr_as_buffer && desc->RayGenerationShaderRecord.StartAddress != 0) {
        auto* dev5 = static_cast<ID3D12Device5*>(dev.backend->NativeDevice5());
        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* raw_cl = nullptr;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE ev = nullptr;
        auto cleanup_dxr = [&]() {
            if (ev) CloseHandle(ev);
            if (fence) fence->Release();
            if (cl4) cl4->Release();
            if (raw_cl) raw_cl->Release();
            if (alloc) alloc->Release();
            if (queue) queue->Release();
        };
        HRESULT hr = dev5->CreateCommandQueue(&qdesc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
        if (SUCCEEDED(hr) && queue) {
            hr = dev5->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                              reinterpret_cast<void**>(&alloc));
        }
        if (SUCCEEDED(hr) && alloc) {
            hr = dev5->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                         __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&raw_cl));
        }
        if (SUCCEEDED(hr) && raw_cl) {
            hr = raw_cl->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4));
        }
        if (SUCCEEDED(hr) && cl4) {
            if (rtpso.root_sig_handle != 0) {
                auto rs_it = dev.root_signatures.find(rtpso.root_sig_handle);
                if (rs_it != dev.root_signatures.end() && rs_it->second->native) {
                    cl4->SetComputeRootSignature(rs_it->second->native);
                }
            }
            cl4->SetPipelineState1(rtpso.native_state_object);

            D3D12_DISPATCH_RAYS_DESC dxr_desc{};
            dxr_desc.RayGenerationShaderRecord.StartAddress = desc->RayGenerationShaderRecord.StartAddress;
            dxr_desc.RayGenerationShaderRecord.SizeInBytes = desc->RayGenerationShaderRecord.SizeInBytes;
            dxr_desc.MissShaderTable.StartAddress = desc->MissShaderTable.StartAddress;
            dxr_desc.MissShaderTable.SizeInBytes = desc->MissShaderTable.SizeInBytes;
            dxr_desc.MissShaderTable.StrideInBytes = desc->MissShaderTable.StrideInBytes;
            dxr_desc.HitGroupTable.StartAddress = desc->HitGroupTable.StartAddress;
            dxr_desc.HitGroupTable.SizeInBytes = desc->HitGroupTable.SizeInBytes;
            dxr_desc.HitGroupTable.StrideInBytes = desc->HitGroupTable.StrideInBytes;
            dxr_desc.CallableShaderTable.StartAddress = desc->CallableShaderTable.StartAddress;
            dxr_desc.CallableShaderTable.SizeInBytes = desc->CallableShaderTable.SizeInBytes;
            dxr_desc.CallableShaderTable.StrideInBytes = desc->CallableShaderTable.StrideInBytes;
            dxr_desc.Width = desc->Width;
            dxr_desc.Height = desc->Height;
            dxr_desc.Depth = depth;
            cl4->DispatchRays(&dxr_desc);

            hr = cl4->Close();
            if (SUCCEEDED(hr)) {
                ID3D12CommandList* lists[] = {cl4};
                queue->ExecuteCommandLists(1, lists);
                hr = dev5->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                       reinterpret_cast<void**>(&fence));
                if (SUCCEEDED(hr) && fence) {
                    ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
                    if (ev) {
                        queue->Signal(fence, 1);
                        if (fence->GetCompletedValue() < 1) {
                            fence->SetEventOnCompletion(1, ev);
                            WaitForSingleObject(ev, 5000);
                        }
                    }
                }
                cleanup_dxr();
                if (out_result) {
                    out_result->UsedHardwareDxr = 1;
                    out_result->FrameHash = rtpso.pso_key ^
                                            (static_cast<uint64_t>(desc->Width) << 16) ^
                                            desc->Height;
                }
                return 0;
            }
        }
        cleanup_dxr();
    }
#endif

    // Software BVH fallback path (WARP / non-DXR adapters / synthetic SBT).
    blackwall::RtDispatchParams rt_params{};
    rt_params.width = desc->Width;
    rt_params.height = desc->Height;
    rt_params.max_bounces = desc->MaxBounces > 0 ? desc->MaxBounces : 2u;

    blackwall::FrameBufferRgba8 frame{};
    auto st = tlas.bvh.RenderScene(rt_params, frame, nullptr);
    if (!st.ok()) {
        return static_cast<int32_t>(st.code);
    }
    if (optional_ppm_path && optional_ppm_path[0] != '\0') {
        auto wst = frame.WritePpm(optional_ppm_path);
        if (!wst.ok()) {
            return static_cast<int32_t>(wst.code);
        }
    }
    if (out_result) {
        out_result->UsedHardwareDxr = 0;
        out_result->FrameHash = frame.ComputeFnv1aHash();
    }
    return 0;
}

int32_t D3D12XboxTraceRayInline(
    uint64_t device_handle,
    uint64_t tlas_handle,
    const SCARLETT_RAY_DESC* ray,
    uint32_t ray_flags,
    uint32_t instance_inclusion_mask,
    SCARLETT_RAY_HIT* out_hit) {
    if (!ray || !out_hit) {
        return -1;
    }
    std::memset(out_hit, 0, sizeof(*out_hit));
    if (instance_inclusion_mask == 0u) {
        return 0;
    }
    (void)ray_flags;

    std::lock_guard<std::mutex> lock(g_mutex);
    auto dev_it = DeviceTable().find(device_handle);
    if (dev_it == DeviceTable().end()) {
        return -2;
    }
    // i751: with the policy armed, an inline trace naming a structure with no
    // build generation is dropped: the hit stays cleared (a miss on the empty
    // valid root) and no host work runs.
    const blackwall::RtUnbuiltPolicy rt_policy = blackwall::ResolveRtUnbuiltPolicyFromEnvironment();
    if (rt_policy.mode == blackwall::RtUnbuiltPolicyMode::kDrop &&
        blackwall::ConsultRtUnbuiltPolicy(tlas_handle, false, rt_policy,
                                          "D3D12XboxTraceRayInline")
            .drop) {
        std::memset(out_hit, 0, sizeof(*out_hit));
        return 0;
    }
    auto as_it = dev_it->second->accel_structs.find(tlas_handle);
    if (as_it == dev_it->second->accel_structs.end()) {
        return -2;
    }

    blackwall::RtRay rt_ray{};
    rt_ray.origin = {ray->Origin[0], ray->Origin[1], ray->Origin[2]};
    rt_ray.direction = {ray->Direction[0], ray->Direction[1], ray->Direction[2]};
    rt_ray.t_min = ray->TMin;
    rt_ray.t_max = ray->TMax;
    blackwall::RtHit hit{};
    if (as_it->second->bvh.TraceRay(rt_ray, hit)) {
        out_hit->Hit = 1;
        out_hit->T = hit.t;
        out_hit->TriangleIndex = hit.triangle_index;
        out_hit->Normal[0] = hit.normal.x;
        out_hit->Normal[1] = hit.normal.y;
        out_hit->Normal[2] = hit.normal.z;
    }
    return 0;
}

int32_t D3D12XboxGetPipelineCacheStats(
    uint64_t device_handle,
    D3D12XBOX_PIPELINE_CACHE_STATS* out_stats) {
    if (!out_stats) {
        return -1;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) {
        return -2;
    }
    const auto& dev = *it->second;
    out_stats->CacheHits = dev.pso_cache_hits;
    out_stats->CacheMisses = dev.pso_cache_misses;
    out_stats->LiveRootSignatures = static_cast<uint32_t>(dev.root_signatures.size());
    out_stats->LiveDescriptorHeaps = static_cast<uint32_t>(dev.descriptor_heaps.size());
    for (const auto& kv : dev.psos) {
        if (kv.second->is_raytracing) {
            ++out_stats->LiveRaytracingPsos;
        } else if (kv.second->is_compute) {
            ++out_stats->LiveComputePsos;
        } else {
            ++out_stats->LiveGraphicsPsos;
        }
    }
    out_stats->LibraryPsoHits = dev.library_pso_hits;
    out_stats->LibraryPsoStores = dev.library_pso_stores;
    out_stats->LibraryCacheWrites = dev.library_cache_writes;
    out_stats->LibraryCacheLoads = dev.library_cache_loads;
    out_stats->LibraryCacheFallbacks = dev.library_cache_fallbacks;
    // F29: the per-state blob cache and the residency of what the device holds.
    out_stats->PsoBlobStores = dev.pso_blob_stores;
    out_stats->PsoBlobLoads = dev.pso_blob_loads;
    out_stats->PsoBlobMisses = dev.pso_blob_misses;
    out_stats->PsoBlobPersistFailures = dev.pso_blob_persist_failures;
    // Issue #577: the writer queue's pending and dropped counts and the
    // read-ahead prefetch's hits, misses, prefetched bytes and refusals.
    const blackwall::gpu::PsoBlobCacheStats blob_stats = dev.pso_blobs.Stats();
    out_stats->PsoBlobPending = blob_stats.pending;
    out_stats->PsoBlobPendingBytes = blob_stats.pending_bytes;
    out_stats->PsoBlobDropped = blob_stats.dropped;
    out_stats->PsoPrefetchHits = blob_stats.prefetch_hits;
    out_stats->PsoPrefetchMisses = blob_stats.prefetch_misses;
    out_stats->PsoPrefetchedBytes = blob_stats.prefetched_bytes;
    out_stats->PsoPrefetchRefused = blob_stats.prefetch_refused;
    // Issue #996: the constant-specialized PSO twin counters.
    out_stats->PsoConstTwinTwins = dev.pso_const_twin_twins;
    out_stats->PsoConstTwinCompiles = dev.pso_const_twin_compiles;
    out_stats->PsoConstTwinCompileFailures = dev.pso_const_twin_compile_failures;
    out_stats->PsoConstTwinHits = dev.pso_const_twin_hits;
    out_stats->PsoConstTwinFallbacks = dev.pso_const_twin_fallbacks;
    // Issue #997: the cull-chain states protection kept resident and the compile
    // grace's held, promoted and expired draw counts.
    out_stats->PsoCullChainRetained = dev.pso_residency.Stats().retained_cull_chain;
    const blackwall::gpu::CompileGraceStats compile_grace = ShimPipelineCompileGrace().Stats();
    out_stats->PsoCompileGraceHeld = compile_grace.held;
    out_stats->PsoCompileGracePromoted = compile_grace.promoted;
    out_stats->PsoCompileGraceExpired = compile_grace.expired;
    out_stats->PsoColdEvictions = dev.pso_cold_evictions;
    out_stats->PsoHostResidentGraphics = dev.pso_residency.resident_graphics();
    out_stats->PsoCompilerFaults = g_pso_compiler_faults.load(std::memory_order_relaxed);
    // Issue #1104: guarded pipeline-compile failures and latched removals.
    out_stats->PsoCompileFailures = g_pso_compile_failures.load(std::memory_order_relaxed);
    out_stats->PsoCompileRemovals = g_pso_compile_removals.load(std::memory_order_relaxed);
    // Issue #1122: guarded compiles answered from the removal latch without a
    // host call.
    out_stats->PsoCompileRemovalSkips =
        g_pso_compile_removal_skips.load(std::memory_order_relaxed);
    // Issue #1194: failed resource creations and the latched removals among them.
    out_stats->ResourceCreateFailures =
        g_resource_create_failures.load(std::memory_order_relaxed);
    out_stats->ResourceCreateRemovals =
        g_resource_create_removals.load(std::memory_order_relaxed);
    // Issue #576: the in-run preload counters and the device lift cache's own
    // hit and miss counts, so a boot reports what was preloaded, deferred and
    // refused and whether a later state reused the preloaded module.
    const blackwall::gpu::PipelinePreloadStats preload = ShimPreloadStatsFor(dev.preload_run);
    out_stats->PsoPreloadEntries = preload.entries;
    out_stats->PsoPreloadUnique = preload.unique;
    out_stats->PsoPreloadAdmitted = preload.admitted;
    out_stats->PsoPreloadSubmitted = preload.submitted;
    out_stats->PsoPreloaded = preload.preloaded;
    out_stats->PsoPreloadDeferred = preload.deferred;
    out_stats->PsoPreloadRefused = preload.refused;
    out_stats->PsoPreloadCancelled = preload.cancelled;
    out_stats->PsoPreloadAdmittedBytes = preload.admitted_bytes;
    out_stats->PsoPreloadStopReason = static_cast<uint64_t>(preload.stop);
    out_stats->PsoPreloadHostBuilt = preload.host_pso_built;
    out_stats->PsoPreloadIdentityRefused = preload.identity_refused;
    // Issue #1149: host PSO builds the preload refused and host PSOs a frame
    // creation adopted under the book key.
    out_stats->PsoPreloadHostRefused = preload.host_pso_refused;
    out_stats->PsoPreloadHostAdopted =
        dev.preload_host_counts != nullptr
            ? dev.preload_host_counts->adopted.load(std::memory_order_relaxed)
            : 0u;
    // Issue #1147: the opt-in VS digest skip and dump counters.
    const blackwall::gpu::PipelineVsDigestState::Stats digest_stats =
        ShimPipelineVsDigestState().ReadStats();
    out_stats->PsoVsDigestSkipped = digest_stats.skipped;
    out_stats->PsoVsDigestDumped = digest_stats.dumped;
    if (dev.backend != nullptr) {
        const blackwall::rdna2::LiftCache* lift_cache = dev.backend->LiftCacheIfCreated();
        if (lift_cache != nullptr) {
            const blackwall::rdna2::LiftCacheStats lift = lift_cache->Stats();
            out_stats->LiftCacheHits = lift.hits;
            out_stats->LiftCacheMisses = lift.misses;
        }
    }
    return 0;
}

// Issue #1198: the cache key, fixed-function digest and pre-#1198 key of one
// graphics state a handle-path creation built, so a test can assert distinct
// states carry distinct keys without reaching into the shim's tables.
int32_t BlackwallGetPipelineStateKeys(uint64_t device_handle, uint64_t pso_handle,
                                      D3D12XBOX_PIPELINE_STATE_KEYS* out_keys) {
    if (!out_keys) return -1;
    std::memset(out_keys, 0, sizeof(*out_keys));
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = DeviceTable().find(device_handle);
    if (it == DeviceTable().end()) return -2;
    auto pso_it = it->second->psos.find(pso_handle);
    if (pso_it == it->second->psos.end()) return -2;
    out_keys->StateKey = pso_it->second->pso_key;
    out_keys->FixedFunctionKey = pso_it->second->fixed_function_key;
    out_keys->LegacyKey = pso_it->second->legacy_pso_key;
    return 0;
}

