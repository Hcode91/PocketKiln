namespace std {
template<class C> struct char_traits {};
template<class C> struct allocator {};
struct locale { void *imp; locale(); ~locale(); };
struct ios_base { virtual ~ios_base(); int prec, width, flags, exc, state; void *cb; int wz[2]; int lw[16]; int wsize; void *word; locale loc; ios_base(); };
template<class C, class T> struct basic_streambuf { virtual ~basic_streambuf(); C *ib,*ic,*ie,*ob,*oc,*oe; locale l; virtual void imbue(); virtual void setbuf(); virtual void seekoff(); virtual void seekpos(); virtual int sync(); virtual int showmanyc(); virtual int xsgetn(); virtual int underflow(); virtual int uflow(); virtual int pbackfail(); virtual int xsputn(); virtual int overflow(); };
template<class C, class T> struct basic_ios : ios_base { void *tie; C fill; bool fi; basic_streambuf<C,T> *sb; void *ct, *np, *ng; virtual ~basic_ios(); basic_ios(); };
template<class C, class T> struct basic_istream : virtual basic_ios<C,T> { int gcount; virtual ~basic_istream(); basic_istream(); };
template<class C, class T> struct basic_ostream : virtual basic_ios<C,T> { virtual ~basic_ostream(); basic_ostream(); };
template<class C, class T> struct basic_iostream : basic_istream<C,T>, basic_ostream<C,T> { virtual ~basic_iostream(); basic_iostream(); };
template<class C, class T, class A> struct basic_string { C *p; };
template<class C, class T, class A> struct basic_stringbuf : basic_streambuf<C,T> { int mode; basic_string<C,T,A> s; virtual ~basic_stringbuf(); basic_stringbuf(); };
template<class C, class T, class A> struct basic_stringstream : basic_iostream<C,T> { basic_stringbuf<C,T,A> sb; virtual ~basic_stringstream(); basic_stringstream(); };
template<class C, class T, class A> struct basic_ostringstream : basic_ostream<C,T> { basic_stringbuf<C,T,A> sb; virtual ~basic_ostringstream(); basic_ostringstream(); };
template<class C, class T, class A> struct basic_istringstream : basic_istream<C,T> { basic_stringbuf<C,T,A> sb; virtual ~basic_istringstream(); basic_istringstream(); };
#define ALL(C) \
template<class C2,class T> basic_ios<C2,T>::~basic_ios(){} template<class C2,class T> basic_ios<C2,T>::basic_ios(){} \
template<class C2,class T> basic_istream<C2,T>::~basic_istream(){} template<class C2,class T> basic_istream<C2,T>::basic_istream(){}
}
using namespace std;
template<class C,class T> basic_streambuf<C,T>::~basic_streambuf(){}
template<class C,class T> void basic_streambuf<C,T>::imbue(){} 
template<class C,class T> void basic_streambuf<C,T>::setbuf(){} template<class C,class T> void basic_streambuf<C,T>::seekoff(){} template<class C,class T> void basic_streambuf<C,T>::seekpos(){}
template<class C,class T> int basic_streambuf<C,T>::sync(){return 0;} template<class C,class T> int basic_streambuf<C,T>::showmanyc(){return 0;} template<class C,class T> int basic_streambuf<C,T>::xsgetn(){return 0;}
template<class C,class T> int basic_streambuf<C,T>::underflow(){return 0;} template<class C,class T> int basic_streambuf<C,T>::uflow(){return 0;} template<class C,class T> int basic_streambuf<C,T>::pbackfail(){return 0;}
template<class C,class T> int basic_streambuf<C,T>::xsputn(){return 0;} template<class C,class T> int basic_streambuf<C,T>::overflow(){return 0;}
template<class C,class T> basic_ios<C,T>::~basic_ios(){} template<class C,class T> basic_ios<C,T>::basic_ios(){}
template<class C,class T> basic_istream<C,T>::~basic_istream(){} template<class C,class T> basic_istream<C,T>::basic_istream(){}
template<class C,class T> basic_ostream<C,T>::~basic_ostream(){} template<class C,class T> basic_ostream<C,T>::basic_ostream(){}
template<class C,class T> basic_iostream<C,T>::~basic_iostream(){} template<class C,class T> basic_iostream<C,T>::basic_iostream(){}
template<class C,class T,class A> basic_stringbuf<C,T,A>::~basic_stringbuf(){} template<class C,class T,class A> basic_stringbuf<C,T,A>::basic_stringbuf(){}
template<class C,class T,class A> basic_stringstream<C,T,A>::~basic_stringstream(){} template<class C,class T,class A> basic_stringstream<C,T,A>::basic_stringstream(){}
template<class C,class T,class A> basic_ostringstream<C,T,A>::~basic_ostringstream(){} template<class C,class T,class A> basic_ostringstream<C,T,A>::basic_ostringstream(){}
template<class C,class T,class A> basic_istringstream<C,T,A>::~basic_istringstream(){} template<class C,class T,class A> basic_istringstream<C,T,A>::basic_istringstream(){}
template struct std::basic_streambuf<char,char_traits<char> >; template struct std::basic_streambuf<wchar_t,char_traits<wchar_t> >;
template struct std::basic_ios<char,char_traits<char> >; template struct std::basic_ios<wchar_t,char_traits<wchar_t> >;
template struct std::basic_istream<char,char_traits<char> >; template struct std::basic_ostream<char,char_traits<char> >; template struct std::basic_iostream<char,char_traits<char> >;
template struct std::basic_istream<wchar_t,char_traits<wchar_t> >; template struct std::basic_ostream<wchar_t,char_traits<wchar_t> >; template struct std::basic_iostream<wchar_t,char_traits<wchar_t> >;
template struct std::basic_stringbuf<char,char_traits<char>,allocator<char> >; template struct std::basic_stringbuf<wchar_t,char_traits<wchar_t>,allocator<wchar_t> >;
template struct std::basic_stringstream<char,char_traits<char>,allocator<char> >; template struct std::basic_stringstream<wchar_t,char_traits<wchar_t>,allocator<wchar_t> >;
template struct std::basic_ostringstream<char,char_traits<char>,allocator<char> >; template struct std::basic_ostringstream<wchar_t,char_traits<wchar_t>,allocator<wchar_t> >;
template struct std::basic_istringstream<char,char_traits<char>,allocator<char> >; template struct std::basic_istringstream<wchar_t,char_traits<wchar_t>,allocator<wchar_t> >;
