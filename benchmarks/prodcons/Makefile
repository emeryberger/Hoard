include ../Makefile.inc

TARGET = prodcons

$(TARGET): prodcons.cpp
	$(CXX) -std=c++17 $(CXXFLAGS) prodcons.cpp -o $(TARGET) -lpthread

clean:
	rm -f $(TARGET)
