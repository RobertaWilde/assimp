/*
---------------------------------------------------------------------------
Open Asset Import Library (assimp)
---------------------------------------------------------------------------

Copyright (c) 2006-2026, assimp team

All rights reserved.

Redistribution and use of this software in source and binary forms,
with or without modification, are permitted provided that the following
conditions are met:

* Redistributions of source code must retain the above
  copyright notice, this list of conditions and the
  following disclaimer.

* Redistributions in binary form must reproduce the above
  copyright notice, this list of conditions and the
  following disclaimer in the documentation and/or other
  materials provided with the distribution.

* Neither the name of the assimp team, nor the names of its
  contributors may be used to endorse or promote products
  derived from this software without specific prior
  written permission of the assimp team.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
---------------------------------------------------------------------------
*/

#include "TangentSpaceProcess.h"

#include <assimp/DefaultLogger.hpp>
#include <assimp/postprocess.h>
#include <assimp/config.h>

#include <algorithm>
#include <utility>

namespace Assimp {

TangentSpaceProcess::TangentSpaceProcess() = default;

TangentSpaceReport TangentSpaceProcess::TakeReport() {
    return std::move(mReport);
}

bool TangentSpaceProcess::IsActive(unsigned int pFlags) const {
    return (pFlags & aiProcess_CalcTangentSpace) != 0;
}

void TangentSpaceProcess::SetupProperties(const Importer *pImp) {
    ai_assert(pImp != nullptr);

    const int sourceChannel = pImp->GetPropertyInteger(AI_CONFIG_PP_CT_TEXTURE_CHANNEL_INDEX, 0);
    mOptions.uvChannel = static_cast<unsigned int>(std::max(0, sourceChannel));
    mOptions.uvChannel = std::min(mOptions.uvChannel, AI_MAX_NUMBER_OF_TEXTURECOORDS - 1u);

    const int policy = pImp->GetPropertyInteger(AI_CONFIG_PP_TS_POLICY,
            static_cast<int>(TangentPolicy::RepairCompatible));
    if (policy >= static_cast<int>(TangentPolicy::ValidateOnly) &&
            policy <= static_cast<int>(TangentPolicy::ReconstructAll)) {
        mOptions.policy = static_cast<TangentPolicy>(policy);
    }

    mOptions.buildTable = pImp->GetPropertyBool(AI_CONFIG_PP_TS_BUILD_TABLE, true);
    mOptions.correctChirality = pImp->GetPropertyBool(AI_CONFIG_PP_TS_CORRECT_CHIRALITY, true);
}

void TangentSpaceProcess::Execute(aiScene *pScene) {
    ai_assert(pScene != nullptr);
    mReport.Clear();
    mReport = TangentSpaceService::RebuildScene(*pScene, mOptions);

    const TangentSpaceStatistics &stats = mReport.statistics;
    ASSIMP_LOG_INFO("TangentSpaceProcess: vertices=", stats.vertices,
            ", triangles=", stats.triangles,
            ", reconstructed=", stats.reconstructedVertices,
            ", corrected=", stats.correctedVertices,
            ", chirality mismatches=", stats.chiralityMismatches,
            ", mirrored UV triangles=", stats.mirroredUVTriangles,
            ", UV degenerates=", stats.uvDegenerateTriangles,
            ", zero-area triangles=", stats.zeroAreaTriangles,
            ", elapsed=", mReport.elapsedMilliseconds, " ms");

    for (const TangentSpaceIssue &issue : mReport.issues) {
        if (issue.severity == TangentIssueSeverity::Error) {
            ASSIMP_LOG_ERROR("TangentSpaceProcess: issue_code=", static_cast<unsigned int>(issue.code),
                    " mesh=", issue.meshIndex, " face=", issue.faceIndex,
                    " vertex=", issue.vertexIndex, ": ", issue.message);
        } else if (issue.severity == TangentIssueSeverity::Warning) {
            ASSIMP_LOG_WARN("TangentSpaceProcess: issue_code=", static_cast<unsigned int>(issue.code),
                    " mesh=", issue.meshIndex, " face=", issue.faceIndex,
                    " vertex=", issue.vertexIndex, ": ", issue.message);
        }
    }
}

} // namespace Assimp
