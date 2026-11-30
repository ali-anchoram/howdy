#ifndef HOWDY_FACE_NETWORKS_HH
#define HOWDY_FACE_NETWORKS_HH

#include <dlib/dnn.h>

// Network layouts from dlib's face_recognition.cpp and cnn_face_detector.cpp.
// Copyright (C) Davis E. King. Distributed under the Boost Software License,
// Version 1.0 (https://www.boost.org/LICENSE_1_0.txt).
namespace howdy {
using namespace dlib;

template <int N, int Stride, typename S>
using Block = affine<con<N, 3, 3, 1, 1, relu<affine<con<N, 3, 3, Stride, Stride, S>>>>>;
template <int N, typename S>
using Residual = relu<add_prev1<Block<N, 1, tag1<S>>>>;
template <int N, typename S>
using Down = relu<add_prev2<avg_pool<2, 2, 2, 2, skip1<tag2<Block<N, 2, tag1<S>>>>>>>;
template <typename S> using Level0 = Down<256, S>;
template <typename S> using Level1 = Residual<256, Residual<256, Down<256, S>>>;
template <typename S> using Level2 = Residual<128, Residual<128, Down<128, S>>>;
template <typename S> using Level3 = Residual<64, Residual<64, Residual<64, Down<64, S>>>>;
template <typename S> using Level4 = Residual<32, Residual<32, Residual<32, S>>>;
using Stem = max_pool<3, 3, 2, 2, relu<affine<con<32, 7, 7, 2, 2, input_rgb_image_sized<150>>>>>;
using Features = Level0<Level1<Level2<Level3<Level4<Stem>>>>>;
using Recognizer = loss_metric<fc_no_bias<128, avg_pool_everything<Features>>>;

template <long N, typename S> using Step = relu<affine<con<N, 5, 5, 2, 2, S>>>;
template <typename S> using Filter = relu<affine<con<45, 5, 5, 1, 1, S>>>;
using DetectorInput = Step<32, Step<32, Step<16, input_rgb_image_pyramid<pyramid_down<6>>>>>;
using CnnDetector = loss_mmod<con<1, 9, 9, 1, 1, Filter<Filter<Filter<DetectorInput>>>>>;
}

#endif
