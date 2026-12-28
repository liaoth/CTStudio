#pragma once

#include "ScanRecipeTypes.h"

namespace ct::acq {
class IMotionController;
bool simulatedStepHold(const ScanRecipe &, const MotionSnapshot &, const SourceSnapshot &,
                       const DetectorSnapshot &);
bool canRotateLinked(const ScanRecipe &recipe, const MotionSnapshot &motion);
bool isLinkedStep(const ScanRecipe &r);
ErrorInfo validateAreaTrajectory(const ScanRecipe &r, const MotionSnapshot &start,
                                 const IMotionController &motion,
                                 const SourceSnapshot *source = nullptr,
                                 const DetectorSnapshot *detector = nullptr);
double projectionAngleDeg(const ScanRecipe &r, std::size_t index);
double projectionLiftMm(const ScanRecipe &r, std::size_t index);
ErrorInfo verifyStepPosition(const ScanRecipe &r, const MotionSnapshot &start,
                             const MotionSnapshot &current, const IMotionController &motion,
                             std::size_t index, double targetAngle);
} // namespace ct::acq
