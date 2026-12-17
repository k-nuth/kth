// Copyright (c) 2016-present Knuth Project developers.
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef KTH_NODE_ZMQ_FEATURE_HPP
#define KTH_NODE_ZMQ_FEATURE_HPP

// Every ZeroMQ notification header includes this one first: without the
// feature none of them can be included (docs/optional-features.md).
#if ! defined(KTH_WITH_ZMQ)
#error "ZeroMQ notifications are an optional feature: build with the Conan option zmq=True."
#endif

#endif // KTH_NODE_ZMQ_FEATURE_HPP
