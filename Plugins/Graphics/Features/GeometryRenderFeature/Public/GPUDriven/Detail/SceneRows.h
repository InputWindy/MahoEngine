// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{
// Dense during import. Transform publications keep the original allocation
// and replace only edited pages. No predecessor packet is retained. Const
// indexing and traversal never allocate. Only editable copies materialize
// a dense vector. Static tables share the import without a page directory.
// Like vector iterators, writable views cannot outlive edits or publication.
template<class T, bool Paged = true>
class TSceneRows
{
    using FRows = std::vector<T>;
    // A large packet usually edits just one page. Split its directory as
    // well, so unrelated pages need neither refcount changes nor row scans.
    static constexpr std::size_t GroupSize = 64;
    using FGroup = std::array<std::shared_ptr<FRows>, GroupSize>;
    using FPages = std::vector<std::shared_ptr<FGroup>>;
    std::shared_ptr<FRows> Base = std::make_shared<FRows>();
    std::shared_ptr<FPages> Pages;
    // Only the importer can verify no mutable references or iterators have
    // escaped. Preserve value semantics when copying editable user packets.
    friend class FSceneCompiler;
    bool Sealed = false;

    const FGroup* Group(std::size_t I) const noexcept
    {
        return Pages ? (*Pages)[I].get() : nullptr;
    }
    const FRows* Override(std::size_t Index) const noexcept
    {
        const auto* G = Group(Index / GroupSize);
        return G ? (*G)[Index % GroupSize].get() : nullptr;
    }

    struct FRead
    {
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;
        using pointer = const T*;
        using reference = const T&;
        const TSceneRows* Source{};
        std::size_t Index{};
        reference operator*() const noexcept { return (*Source)[Index]; }
        pointer operator->() const noexcept { return &**this; }
        FRead& operator++() noexcept { ++Index; return *this; }
        FRead operator++(int) noexcept { auto Old = *this; ++Index; return Old; }
        bool operator==(const FRead&) const noexcept = default;
        difference_type operator-(const FRead& Other) const noexcept
        {
            return static_cast<difference_type>(Index) - static_cast<difference_type>(Other.Index);
        }
    };

public:
    TSceneRows() = default;
    TSceneRows(std::initializer_list<T> Values) : Base(std::make_shared<FRows>(Values)) {}
    TSceneRows(TSceneRows&&) noexcept = default;
    TSceneRows& operator=(TSceneRows&&) noexcept = default;
    TSceneRows(const TSceneRows& Other) : Base(Other.Base), Pages(Other.Pages), Sealed(Other.Sealed)
    {
        if (!Sealed) Edit();
    }
    TSceneRows& operator=(const TSceneRows& Other)
    {
        if (this != &Other) *this = TSceneRows(Other);
        return *this;
    }
    using value_type = T;
    static constexpr std::size_t PageSize = 128;

    [[nodiscard]] std::size_t size() const noexcept { return Base->size(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return Base->capacity(); }
    [[nodiscard]] bool empty() const noexcept { return Base->empty(); }
    [[nodiscard]] std::size_t PageCount() const noexcept { return (size()+PageSize-1)/PageSize; }
    // A copy of an editable publication must materialize its own storage.
    [[nodiscard]] bool SharesOnCopy() const noexcept { return Sealed; }
    [[nodiscard]] bool IsPaged() const noexcept { return bool(Pages); }
    [[nodiscard]] bool Owns(const FRows& Rows) const noexcept { return Base.get() == &Rows; }
    [[nodiscard]] std::span<const T> Contiguous() const noexcept
    {
        return Pages ? std::span<const T>{} : std::span<const T>{*Base};
    }

    [[nodiscard]] std::span<const T> Page(std::size_t Index) const noexcept
    {
        if (const auto* Rows = Override(Index)) return *Rows;
        const auto At = Index * PageSize;
        return std::span(*Base).subspan(At, std::min(PageSize, size()-At));
    }

    // Both inputs have the same validated layout. Pointer equality can
    // exclude an entire group only if unedited rows share their base too.
    template<class F>
    void VisitChangedPages(const TSceneRows& Prior, F&& Visit) const requires(Paged)
    {
        if (size()!=Prior.size()) throw std::invalid_argument("Mismatched scene row count");
        const bool SameBase = Base == Prior.Base;
        if (SameBase && Pages == Prior.Pages) return;
        const auto Count = PageCount();
        for (std::size_t First = 0; First < Count; First += GroupSize)
        {
            const auto G = First / GroupSize;
            if (SameBase && Group(G) == Prior.Group(G)) continue;
            const auto End = std::min(Count, First + GroupSize);
            for (auto I = First; I < End; ++I)
            {
                const auto Rows = Page(I), Before = Prior.Page(I);
                if (Rows.data() != Before.data()) Visit(I, Rows, Before);
            }
        }
    }

    // Only while building the next packet, before taking any contiguous
    // views of it. Copy the directory once and each modified page once.
    std::span<T> EditPage(std::size_t Index) requires(Paged)
    {
        Sealed = false;
        if (!Pages) Pages = std::make_shared<FPages>((PageCount()+GroupSize-1)/GroupSize);
        else if (Pages.use_count() != 1) Pages = std::make_shared<FPages>(*Pages);
        auto& G = (*Pages)[Index / GroupSize];
        if (!G) G = std::make_shared<FGroup>();
        else if (G.use_count() != 1) G = std::make_shared<FGroup>(*G);
        auto& Rows = (*G)[Index % GroupSize];
        if (!Rows || Rows.use_count() != 1)
        {
            const auto Original = Page(Index);
            Rows = std::make_shared<FRows>(Original.begin(), Original.end());
        }
        return *Rows;
    }

    void CopyTo(FRows& Out) const
    {
        if (!Pages) { Out = *Base; return; }
        Out.clear();
        Out.reserve(size());
        for (std::size_t I = 0; I < PageCount(); ++I)
        {
            const auto Rows = Page(I);
            Out.insert(Out.end(), Rows.begin(), Rows.end());
        }
    }

    FRows& Edit()
    {
        Sealed = false;
        if (Pages || Base.use_count() != 1)
        {
            auto Copy = std::make_shared<FRows>();
            CopyTo(*Copy);
            Base = std::move(Copy);
            Pages.reset();
        }
        return *Base;
    }
    const T& operator[](std::size_t I) const noexcept
    {
        if constexpr (Paged)
            if (const auto* Rows = Override(I/PageSize)) return (*Rows)[I%PageSize];
        return (*Base)[I];
    }
    const T& at(std::size_t I) const
    {
        if (I >= size()) throw std::out_of_range("Scene row");
        return (*this)[I];
    }
    const T& front() const noexcept { return (*this)[0]; }
    const T& back() const noexcept { return (*this)[size()-1]; }
    const T* data() const noexcept requires(!Paged) { return Base->data(); }
    auto begin() const noexcept
    {
        if constexpr (Paged) return FRead{this,0};
        else return Base->cbegin();
    }
    auto end() const noexcept
    {
        if constexpr (Paged) return FRead{this,size()};
        else return Base->cend();
    }
    T& operator[](std::size_t I) { return Edit()[I]; }
    T& at(std::size_t I) { return Edit().at(I); }
    T& front() { return Edit().front(); }
    T& back() { return Edit().back(); }
    T* data() { return Edit().data(); }
    auto begin() { return Edit().begin(); }
    auto end() { return Edit().end(); }
    void clear() { Edit().clear(); }
    void assign(std::size_t Count, const T& Value) { Edit().assign(Count, Value); }
    void reserve(std::size_t Count) { Edit().reserve(Count); }
    void resize(std::size_t Count, const T& Value = {}) { Edit().resize(Count, Value); }
    void pop_back() { Edit().pop_back(); }
    template<class... Args>
    auto insert(typename FRows::iterator Position, Args&&... Values)
    {
        return Edit().insert(Position, std::forward<Args>(Values)...);
    }
    void push_back(const T& Row) { Edit().push_back(Row); }
    template<class... Args>
    T& emplace_back(Args&&... Values) { return Edit().emplace_back(std::forward<Args>(Values)...); }
};
} // namespace Maho::GPUDriven
