#pragma once
// Filter for querying 
#include <type_traits>
#include <carbon/meta/type_list.hpp>

// Parser for querying, allowing queries to be defined within a single parameter pack. (static registration) 
namespace filter {
  template <typename... Ts> 
  struct With {};

  template <typename... Ts> 
  struct Without {}; 

  template<typename T>
  struct is_with : std::false_type {};

  template<typename... Ts>
  struct is_with<With<Ts...>> : std::true_type {};

  template<typename T>
  struct is_without : std::false_type {};

  template<typename... Ts>
  struct is_without<Without<Ts...>> : std::true_type {};

  template<typename QueryTypes, typename WithTypes, typename WithoutTypes> struct QueryLayout {
    using queries  = QueryTypes;
    using withs    = WithTypes;
    using withouts = WithoutTypes;

    private:
      template<typename A, typename B>
      struct access_conflict : std::integral_constant<bool, std::is_same<typename std::remove_const<A>::type, typename std::remove_const<B>::type>::value && (!std::is_const<A>::value || !std::is_const<B>::value)> {};

      template<typename A, typename List> struct conflicts_any;
      template<typename A> struct conflicts_any<A, meta::type_list<>> : std::false_type {};
      template<typename A, typename B, typename... Bs>
      struct conflicts_any<A, meta::type_list<B, Bs...>> : std::integral_constant<bool, access_conflict<A, B>::value || conflicts_any<A, meta::type_list<Bs...>>::value> {};

      template<typename L1, typename L2> struct lists_conflict;
      template<typename L2> struct lists_conflict<meta::type_list<>, L2> : std::false_type {};
      template<typename A, typename... As, typename L2> struct lists_conflict<meta::type_list<A, As...>, L2> : std::integral_constant<bool, conflicts_any<A, L2>::value || lists_conflict<meta::type_list<As...>, L2>::value> {};

    public:
      template<typename Other> struct conflicts_with : lists_conflict<QueryTypes, typename Other::queries> {};
    };

  template<typename QueryList, typename WithList, typename WithoutList, typename... Remaining> struct Parse;
  template<typename QueryList, typename WithList, typename WithoutList>
    struct Parse<QueryList, WithList, WithoutList> {
      using type = QueryLayout<QueryList, WithList, WithoutList>;
    };

  template<typename... Qs, typename WithList, typename WithoutList, typename T, typename... Rest>
  struct Parse<meta::type_list<Qs...>, WithList, WithoutList, T, Rest...> {
    using type = typename Parse<meta::type_list<Qs..., T>, WithList, WithoutList, Rest...>::type;
  };

  template<typename... Qs, typename... Ws, typename WithoutList, typename... Added, typename... Rest>
  struct Parse<meta::type_list<Qs...>, meta::type_list<Ws...>, WithoutList, With<Added...>, Rest...> {
    using type = typename Parse<meta::type_list<Qs...>, meta::type_list<Ws..., Added...>, WithoutList, Rest...>::type;
  };

  template<typename... Qs, typename Withs, typename... WOs, typename... Added, typename... Rest>
  struct Parse<meta::type_list<Qs...>, Withs, meta::type_list<WOs...>, Without<Added...>, Rest...>{
    using type = typename Parse<meta::type_list<Qs...>, Withs, meta::type_list<WOs..., Added...>, Rest...>::type;
  };
  template <typename... Ts>
  using Query = typename Parse<meta::type_list<>, meta::type_list<>, meta::type_list<>, Ts...>::type;
}
