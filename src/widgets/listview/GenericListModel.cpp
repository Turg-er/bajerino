// SPDX-FileCopyrightText: 2020 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/listview/GenericListModel.hpp"

namespace chatterino {

GenericListModel::GenericListModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int GenericListModel::rowCount(const QModelIndex & /*parent*/) const
{
    return this->items_.size();
}

QVariant GenericListModel::data(const QModelIndex &index, int /* role */) const
{
    if (!index.isValid())
    {
        return {};
    }

    if (index.row() >= static_cast<int>(this->items_.size()))
    {
        return {};
    }

    auto *item = this->items_[index.row()].get();
    // See https://stackoverflow.com/a/44503822 .
    return QVariant::fromValue(static_cast<void *>(item));
}

void GenericListModel::addItem(std::unique_ptr<GenericListItem> item)
{
    // {begin,end}InsertRows needs to be called to notify attached views
    this->beginInsertRows(QModelIndex(), this->items_.size(),
                          this->items_.size());
    this->items_.push_back(std::move(item));
    this->endInsertRows();
}

void GenericListModel::addItems(
    std::vector<std::unique_ptr<GenericListItem>> items)
{
    if (items.empty())
    {
        return;
    }

    const int first = static_cast<int>(this->items_.size());
    const int last = first + static_cast<int>(items.size()) - 1;
    this->beginInsertRows(QModelIndex(), first, last);
    this->items_.reserve(this->items_.size() + items.size());
    for (auto &item : items)
    {
        this->items_.push_back(std::move(item));
    }
    this->endInsertRows();
}

void GenericListModel::clear()
{
    if (this->items_.empty())
    {
        return;
    }

    // {begin,end}RemoveRows needs to be called to notify attached views
    this->beginRemoveRows(QModelIndex(), 0, this->items_.size() - 1);

    // clear
    this->items_.clear();

    this->endRemoveRows();
}

void GenericListModel::reserve(size_t capacity)
{
    this->items_.reserve(capacity);
}

}  // namespace chatterino
