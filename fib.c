#include <stdio.h>
#include "dummy_main.h"

long long fib(int n){
	if(n < 2){
		return 1;
	}
	else{
		return fib(n-1)+fib(n-2);
	}
}

int main(int argc, char** argv){
	printf("%lld\n",fib(46));
	return 0;
}
