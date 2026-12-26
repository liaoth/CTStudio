#pragma once

class parameters;

namespace ct::recon::detail {

// Exact multi-threaded CPU flat-panel cone-beam forward projector matching LEAP GPU geometry
// (supports TX `tau`, Half-Fan offset detector, detector in-plane tilt, and ZYX volume order
// without upstream LEAP 63c95445's `projectors_SF_cpu.cpp:1139` early `break;` bug).
bool cpuForwardProjectConeBeam(const parameters &params, float *projOut, const float *volInZyx);

// Exact multi-threaded CPU flat-panel cone-beam FDK weighted backprojector matching LEAP GPU
// geometry & FBPscalar normalization (supports TX `tau`, Half-Fan offset detector, detector tilt,
// ZYX volume order, and sub-row slabs without upstream LEAP 63c95445's `projectionDataFirstRow`
// stride mismatch or `projectors_SF_cpu.cpp:1647` early `break;` / missing FDK weight bugs).
bool cpuBackprojectFilteredConeBeam(const parameters &params, const float *filteredProj, float *volOutZyx);

} // namespace ct::recon::detail
