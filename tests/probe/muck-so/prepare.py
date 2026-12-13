"""Generate an isolated Triton source tree for the Muck stream-output survey."""
from pathlib import Path
import shutil

root = Path(__file__).resolve().parents[3]
out = root / 'out/so2539'
triton = out / 'triton'
shutil.copytree(root / 'upstream/triton/mesa/src/virtio/neptune/triton', triton, dirs_exist_ok=True)


def change(file, old, new, count=1):
    path = triton / ('triton' + file)
    text = path.read_text()
    if text.count(old) != count:
        raise ValueError(old)
    path.write_text(text.replace(old, new))


change('.h', '    struct TRITON_SHADER           *pCurrentGS;', '''    struct TRITON_SHADER           *pCurrentGS;
    UINT soTraceTargets;
    UINT soTraceBinds, soTraceMisses, soTraceDraws, soTraceBadDraws;''')
change('Shader.c', '    if (!pArgs->pShaderCode) {', '''    TR_LOG("SOProbe CreateGSWithSO gs=%llu code=%d entries=%u strides=%u raster=0x%x",
           s->cookie, !!pArgs->pShaderCode, pArgs->NumEntries, pArgs->NumStrides, pArgs->RasterizedStream);
    for (UINT i = 0; i < pArgs->NumEntries; ++i) {
        const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *d = &pArgs->pOutputStreamDecl[i];
        TR_LOG("SOProbe decl gs=%llu index=%u stream=%u slot=%u reg=%u mask=0x%x",
               s->cookie, i, d->Stream, d->OutputSlot, d->RegisterIndex, d->RegisterMask);
    }
    for (UINT i = 0; i < pArgs->NumStrides; ++i)
        TR_LOG("SOProbe stride gs=%llu slot=%u bytes=%u", s->cookie, i, pArgs->BufferStridesInBytes[i]);
    if (!pArgs->pShaderCode) {''')
change('Shader.c', 'static void tritonBindSoOnlyGS(PTRITON_DEVICE pD)',
       'static void tritonBindSoOnlyGS(PTRITON_DEVICE pD, const char *caller)', 2)
change('Shader.c', 'tritonBindSoOnlyGS(pD);', 'tritonBindSoOnlyGS(pD, __func__);', 3)
change('Shader.c', '    pD->pCurrentGS = s;', '''    if (pD->pCurrentGS && pD->pCurrentGS->fSoOnly && pD->soTraceBinds < 48)
        TR_LOG("SOProbe replace gs=%llu next=%llu", pD->pCurrentGS->cookie, s ? s->cookie : 0ULL);
    pD->pCurrentGS = s;''')
change('Shader.c', '''        if (tritonFillSoDecl(src->pBytecode, src->cbBytecode, gs->pSoDecl,
                             gs->cSoDecl, TRUE, soEntries, dxsigs))''', '''        BOOL match = tritonFillSoDecl(src->pBytecode, src->cbBytecode, gs->pSoDecl,
                                      gs->cSoDecl, TRUE, soEntries, dxsigs);
        UINT seq = ++pD->soTraceBinds;
        if (!match) ++pD->soTraceMisses;
        if (seq <= 48 || (!match && pD->soTraceMisses <= 12)) {
            UINT n = tritonDxbcParseSig(src->pBytecode, src->cbBytecode, FALSE, dxsigs, 128);
            TR_LOG("SOProbe bind seq=%u caller=%s gs=%llu src=%llu stage=%s outputs=%u match=%d targets=0x%x",
                   seq, caller, gs->cookie, src->cookie, pD->pCurrentDS ? "DS" : "VS", n, match, pD->soTraceTargets);
            for (UINT i = 0; i < n; ++i) {
                const TritonDxbcSig *a = &dxsigs[i];
                TR_LOG("SOProbe sig src=%llu stream=%u reg=%u mask=0x%x semantic=%.63s%u",
                       src->cookie, a->Stream, a->Register, a->Mask, a->Name, a->SemanticIndex);
            }
        }
        if (match)''')
change('Shader.c', '            if (FAILED(hr)) {\n                TR_LOG("SO-only GS:', '''            if (seq <= 48 || FAILED(hr))
                TR_LOG("SOProbe result seq=%u dxvkCalled=1 hr=0x%08lx", seq, hr);
            if (FAILED(hr)) {
                TR_LOG("SO-only GS:''')
change('State.c', '    ID3D11DeviceContext1_SOSetTargets(pD->pCtx1, NumBuffers, aBuf, aOff);',
       '''    pD->soTraceTargets = 0;
    for (UINT i = 0; i < NumBuffers; ++i)
        if (aBuf[i]) pD->soTraceTargets |= 1u << i;
    ID3D11DeviceContext1_SOSetTargets(pD->pCtx1, NumBuffers, aBuf, aOff);''')
change('State.c', '#include "triton_log.h"', '''#include "triton_log.h"

static void traceSoDraw(PTRITON_DEVICE d, const char *op)
{
    PTRITON_SHADER g = d->pCurrentGS;
    if (!g || !g->fSoOnly) return;
    UINT n = ++d->soTraceDraws;
    if (!g->pSoOnlyGS) ++d->soTraceBadDraws;
    if (n <= 24 || (!g->pSoOnlyGS && d->soTraceBadDraws <= 12))
        TR_LOG("SOProbe draw op=%s gs=%llu src=%llu ready=%d targets=0x%x", op, g->cookie,
               g->SoSourceCookie, !!g->pSoOnlyGS, d->soTraceTargets);
}''')
for op in ['Draw', 'DrawIndexed', 'DrawInstanced', 'DrawIndexedInstanced', 'DrawAuto',
           'DrawInstancedIndirect', 'DrawIndexedInstancedIndirect']:
    call = '    ID3D11DeviceContext1_' + op + '('
    change('State.c', call, '    traceSoDraw(pD, __func__);\n' + call)
change('Shader.c', '    if (pD && pD->pCurrentGS == s) pD->pCurrentGS = NULL;', '''    if (pD && s->fSoOnly)
        TR_LOG("SOProbe destroy gs=%llu device totals binds=%u mismatches=%u draws=%u missing=%u",
               s->cookie, pD->soTraceBinds, pD->soTraceMisses, pD->soTraceDraws, pD->soTraceBadDraws);
    if (pD && pD->pCurrentGS == s) pD->pCurrentGS = NULL;''')
script = (root / 'build/build_umd.sh').read_text()
script = script.replace('R=$(cd "$(dirname "$0")/.." && pwd)', 'R=$PWD')
script = script.replace('$N/triton', str(triton)).replace('$R/out/umd3d', str(out / 'umd3d'))
(out / 'build.sh').write_text(script)
