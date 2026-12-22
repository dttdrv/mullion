/* 
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 * 
 * Derived from a part of DXVK (originally under zlib License), 
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#include <algorithm>
#include <cstring>
#include <new>
#include <ranges>

#include "com_private_data.hpp"

namespace mullion {

ComPrivateDataEntry::ComPrivateDataEntry(REFGUID guid, std::span<const BYTE> data)
    : m_guid(guid), m_value(std::vector<BYTE>(data.begin(), data.end())) {}

ComPrivateDataEntry::ComPrivateDataEntry(REFGUID guid, const IUnknown *iface)
    : m_guid(guid), m_value(Com<IUnknown>(const_cast<IUnknown *>(iface))) {}

HRESULT ComPrivateDataEntry::get(UINT &size, void *data) const {
  UINT minSize = 0;
  if (std::holds_alternative<Com<IUnknown>>(m_value))
    minSize = sizeof(IUnknown *);
  else if (auto *bytes = std::get_if<std::vector<BYTE>>(&m_value))
    minSize = UINT(bytes->size());

  if (!data) {
    size = minSize;
    return S_OK;
  }

  HRESULT result = size < minSize ? DXGI_ERROR_MORE_DATA : S_OK;

  if (size >= minSize) {
    if (auto *iface = std::get_if<Com<IUnknown>>(&m_value)) {
      IUnknown *ptr = iface->ref();
      std::memcpy(data, &ptr, minSize);
    } else if (auto *bytes = std::get_if<std::vector<BYTE>>(&m_value); bytes && minSize) {
      std::memcpy(data, bytes->data(), minSize);
    }
  }

  size = minSize;
  return result;
}

HRESULT ComPrivateData::setData(REFGUID guid, UINT size, const void *data) {
  if (!data)
    return std::erase_if(m_entries, [&](const auto &e) { return e.hasGuid(guid); }) ? S_OK : S_FALSE;
  try {
    this->insertEntry(ComPrivateDataEntry(guid, std::span<const BYTE>(static_cast<const BYTE *>(data), size)));
    return S_OK;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
}

HRESULT ComPrivateData::setInterface(REFGUID guid, const IUnknown *iface) {
  try {
    this->insertEntry(ComPrivateDataEntry(guid, iface));
    return S_OK;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
}

HRESULT ComPrivateData::getData(REFGUID guid, UINT *size, void *data) {
  if (!size)
    return E_INVALIDARG;

  auto entry = this->findEntry(guid);

  if (!entry) {
    *size = 0;
    return DXGI_ERROR_NOT_FOUND;
  }

  return entry->get(*size, data);
}

ComPrivateDataEntry *ComPrivateData::findEntry(REFGUID guid) {
  auto it = std::ranges::find_if(m_entries, [&](const auto &e) { return e.hasGuid(guid); });
  return it != m_entries.end() ? &*it : nullptr;
}

void ComPrivateData::insertEntry(ComPrivateDataEntry &&entry) {
  ComPrivateDataEntry srcEntry = std::move(entry);
  ComPrivateDataEntry *dstEntry = this->findEntry(srcEntry.guid());

  if (dstEntry)
    *dstEntry = std::move(srcEntry);
  else
    m_entries.push_back(std::move(srcEntry));
}

HRESULT ConcurrentComPrivateData::setData(REFGUID guid, UINT size, const void *data) {
  std::scoped_lock<mullion::mutex> lock(mutex_);
  return ComPrivateData::setData(guid, size, data);
}

HRESULT ConcurrentComPrivateData::setInterface(REFGUID guid, const IUnknown *iface) {
  std::scoped_lock<mullion::mutex> lock(mutex_);
  return ComPrivateData::setInterface(guid, iface);
}

HRESULT ConcurrentComPrivateData::getData(REFGUID guid, UINT *size, void *data) {
  std::scoped_lock<mullion::mutex> lock(mutex_);
  return ComPrivateData::getData(guid, size, data);
}

} // namespace mullion
