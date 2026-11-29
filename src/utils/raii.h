// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

/**
 * @file raii.h
 * @brief Resource Acquisition Is Initialization (RAII) utility class
 *
 * Provides a generic wrapper for resources that require proper cleanup
 * when they go out of scope, implementing the RAII pattern.
 */

/**
 * @class RAII
 * @brief Generic RAII wrapper for resources with custom deletion
 *
 * @tparam T The type of resource to be managed
 *
 * This class implements the RAII pattern (Resource Acquisition Is Initialization),
 * ensuring that resources are properly cleaned up when they go out of scope.
 * It supports move semantics but disables copying to prevent duplicate resource handling.
 */
template<typename T>
class RAII
{
public:
    /** @typedef Deleter
     * @brief Function pointer type for resource cleanup
     */
    using Deleter = void (*)(T);

    /**
     * @brief Default constructor
     *
     * Creates an empty RAII object with a default-constructed resource
     * and no deleter.
     */
    RAII()
        : _resource(T{})
        , _deleter(nullptr)
    {
    }

    /**
     * @brief Constructor with resource and deleter
     *
     * @param resource The resource to be managed
     * @param deleter Function that will be called to clean up the resource
     */
    RAII(T resource, Deleter deleter)
        : _resource(resource)
        , _deleter(deleter)
    {
    }

    /**
     * @brief Destructor
     *
     * Calls the deleter function on the managed resource if a deleter is set
     */
    ~RAII()
    {
        if(_deleter != nullptr)
            _deleter(_resource);
    }

    /**
     * @brief Copy constructor (deleted)
     *
     * Copying is disabled to prevent multiple objects from managing the same resource
     */
    RAII(const RAII &) = delete;

    /**
     * @brief Copy assignment operator (deleted)
     *
     * Copying is disabled to prevent multiple objects from managing the same resource
     */
    RAII &operator=(const RAII &) = delete;

    /**
     * @brief Move constructor
     *
     * @param other The source object to move from
     *
     * Transfers ownership of the resource from other to this object.
     * Leaves other in a valid but empty state.
     */
    RAII(RAII &&other) noexcept
        : _resource(other._resource)
        , _deleter(other._deleter)
    {
        // reset other's resource
        other._resource = T{};
        other._deleter = nullptr;
    }

    /**
     * @brief Move assignment operator
     *
     * @param other The source object to move from
     * @return RAII& Reference to this object
     *
     * Transfers ownership of the resource from other to this object.
     * Properly cleans up any existing resource in this object.
     * Leaves other in a valid but empty state.
     */
    RAII &operator=(RAII &&other) noexcept
    {
        if(this != &other)
        {
            // delete current resource
            if(_deleter)
                _deleter(_resource);

            // take ownership of other's resource
            _resource = other._resource;
            _deleter = other._deleter;

            // reset other's resource
            other._resource = T{};
            other._deleter = nullptr;
        }

        return *this;
    }

    /**
     * @brief Get the managed resource
     *
     * @return T The resource being managed
     */
    T get() const
    {
        return _resource;
    }

private:
    T _resource;      ///< The managed resource
    Deleter _deleter; ///< Function to clean up the resource
};
