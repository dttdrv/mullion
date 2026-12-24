/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */
#pragma once

#include "com_pointer.hpp"
#include "thread.hpp"
#include <span>
#include <variant>
#include <vector>
#include <unknwn.h>

namespace mullion {

/**
 * \brief Data entry for private storage
 * Stores a single private storage item.
 */
class ComPrivateDataEntry {

public:
  ComPrivateDataEntry() = default;
  ComPrivateDataEntry(REFGUID guid, std::span<const BYTE> data);
  ComPrivateDataEntry(REFGUID guid, const IUnknown *iface);

  REFGUID guid() const { return m_guid; }

  bool hasGuid(REFGUID guid) const { return m_guid == guid; }

  HRESULT get(UINT &size, void *data) const;

private:
  GUID m_guid = __uuidof(IUnknown);
  std::variant<std::monostate, std::vector<BYTE>, Com<IUnknown>> m_value;
};

/**
 * \brief Private storage for DXGI objects
 *
 * Provides storage for application-defined
 * byte arrays or COM interfaces that can be
 * retrieved using GUIDs.
 */
class ComPrivateData {

public:
  HRESULT setData(REFGUID guid, UINT size, const void *data);

  HRESULT setInterface(REFGUID guid, const IUnknown *iface);

  HRESULT getData(REFGUID guid, UINT *size, void *data);

protected:
  std::vector<ComPrivateDataEntry> m_entries;

  ComPrivateDataEntry *findEntry(REFGUID guid);
  void insertEntry(ComPrivateDataEntry &&entry);
};

class ConcurrentComPrivateData : public ComPrivateData {

public:
  HRESULT setData(REFGUID guid, UINT size, const void *data);

  HRESULT setInterface(REFGUID guid, const IUnknown *iface);

  HRESULT getData(REFGUID guid, UINT *size, void *data);

private:
  mullion::mutex mutex_;
};

} // namespace mullion
